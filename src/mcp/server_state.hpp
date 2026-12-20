#pragma once

// The state behind stxlib::mcp::Server (include/stxlib/mcp.hpp), shared by
// server.cpp (lifecycle, tasks, bindings, the request and reply classes)
// and protocol.cpp (messages, methods, results). Private to the
// stxlib::mcp target.
//
// Streams, tasks and channels (I/O migration, 2026-11-29; the STXlib I/O
// layer, docs/dev/io_layer.md):
//
//   input stream ─message event─▶ dispatch ──calls──▶ handlers (N)
//   (the loop's thread)              │                    │
//                                  quick               replies
//                                    ▼                    ▼
//   notify_* (any thread) ──notices──▶ pump ──lanes──▶ output stream
//
// - No reader, dispatcher or writer thread. The input's message event (on
//   the thread serving the loop) parses each line, answers the quick
//   methods (discover, lists, initialize, ping, listen) itself, validates
//   tool arguments, and queues tool calls, reads and prompts to the
//   handler tasks. It never waits: its lines go to `quick` with try_send,
//   and it refuses a message (Take::would_block, the layer's pushback)
//   unless `quick` has room for two; the pump resumes the input as it
//   drains.
// - Handlers' responses and request-scoped notifications (progress,
//   request logs) go through `replies`, whose sends wait for room, ended by
//   the serving context: a request's progress always precedes its
//   response. Change notifications go through `notices`, which drops its
//   oldest record when full (a slow client misses a duplicate
//   list_changed, never a reply).
// - The pump (a lock-free combiner: whoever finds it idle runs it, others
//   leave a request) moves lines from quick, replies and notices into the
//   output's lanes, in chunks the lanes hold. A refused claim
//   (would_block: a client that stopped reading) stops it; the output's
//   writable event runs it again. Nothing waits on the client (B2).
// - wait(): until the input ends, the output fails or stop(); then the
//   serving context ends, the handlers finish and are joined, open
//   subscriptions get their closing responses, the pump sends what is
//   queued, and the output is closed (flushing after the input's end,
//   discarding after stop or a failure). A stop() during the flush turns it
//   into a discard: every wait is ended by its owner.
//
// Locks. `mutex` guards the bindings, the in-flight table, the
// subscriptions, the client identity and the legacy session. It is never
// held while calling a handler or an event callback. The nestings are
// `mutex`, then a channel's lock (a notice sent while the subscriptions are
// read), and `mutex`, then `end_mutex` (the pump, run by that send, reads
// whether the output broke); no channel lock or `end_mutex` is held while
// taking `mutex`, and the pump takes no channel lock while holding
// `end_mutex`.

#include "mcp/schema.hpp"
#include "stxlib/channels.hpp"
#include "stxlib/io.hpp"
#include "stxlib/json.hpp"
#include "stxlib/mcp.hpp"
#include "stxlib/optional.hpp"
#include "stxlib/pipes.hpp"
#include "stxlib/shared.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/vector.hpp"

namespace stxlib::mcp::detail {

// call_capacity is at least request_limit_ceiling: a registered call holds
// an in-flight slot, so the dispatch's try_send never finds calls full.
inline constexpr usize quick_capacity = 64;
inline constexpr usize call_capacity = 256;
inline constexpr usize reply_capacity = 64;
inline constexpr usize notice_capacity = 64;
inline constexpr usize subscription_capacity = 16;
inline constexpr usize request_limit_ceiling = 256;
inline constexpr usize page_entries_ceiling = 4096;
inline constexpr usize message_limit_floor = 1024;
inline constexpr usize message_limit_ceiling = 64 * 1024 * 1024;
inline constexpr usize subscribed_uri_limit = 64;

// ---- bindings --------------------------------------------------------------------

struct ToolBinding final {
    Utf8String name{};
    Utf8String title{};
    Utf8String description{};
    Schema input{};
    Schema output{};
    bool has_output{false};
    ToolAnnotations annotations{};
    ToolHandler handler{nullptr};
    void* binding{nullptr};
};

struct ResourceBinding final {
    // The URI, or the template text when is_template.
    Utf8String uri{};
    bool is_template{false};
    Utf8String name{};
    Utf8String title{};
    Utf8String description{};
    Utf8String mime_type{};
    ResourceHandler handler{nullptr};
    void* binding{nullptr};
};

struct PromptArgumentCopy final {
    Utf8String name{};
    Utf8String description{};
    bool required{false};
};

struct PromptBinding final {
    Utf8String name{};
    Utf8String title{};
    Utf8String description{};
    Vector<PromptArgumentCopy> arguments{};
    PromptHandler handler{nullptr};
    void* binding{nullptr};
};

// A bound skill (SEP-2640): written whole by bind_skill and never changed;
// unbind_skill drops it whole (a read that holds it keeps it to the end).
struct SkillFileCopy final {
    Utf8String path{};      // within the skill: "SKILL.md", "controls/buttons.md"
    Utf8String uri{};       // skill://<skill path>/<path>
    Utf8String mime_type{};
    Vector<Byte> bytes{};
    Utf8String digest{};    // "sha256:" and 64 lowercase hex digits
    bool text{false};       // read back as text (a text type, and UTF-8); else as a blob
};

struct SkillMetadataCopy final {
    Utf8String key{};
    Utf8String value{};
};

struct SkillBinding final {
    Utf8String path{};
    Utf8String root{}; // skill://<path>, the skill's directory
    Utf8String uri{};  // <root>/SKILL.md
    Utf8String name{};
    Utf8String description{};
    Vector<SkillMetadataCopy> metadata{};
    // SKILL.md first, then the supporting files by path (byte order).
    Vector<SkillFileCopy> files{};
};

inline constexpr TextView skill_scheme = "skill://";

struct TemplateParameter final {
    Utf8String name{};
    Utf8String value{};
};

// ---- outgoing ------------------------------------------------------------------------

struct OutRecord final {
    Utf8String line{};
    // A response (counted as a reply), else a notification.
    bool response{false};
};

// ---- requests in flight -----------------------------------------------------------------

struct ServerState;

struct CallRecord final {
    CallRecord(ServerState& owner, const Context& parent) noexcept
        : server(&owner), context(Context::ChildTag{}, parent) {}
    CallRecord(const CallRecord&) = delete;
    CallRecord& operator=(const CallRecord&) = delete;

    ServerState* server;
    // Cancelled by notifications/cancelled; shut_down through its parent,
    // the server's serving context.
    Context context;
    RequestKind kind{RequestKind::listing};
    // The request id as JSON text, written canonically (protocol.cpp).
    Utf8String id_json{};
    // The whole request message.
    JsonDocument document{};
    // tools/call: the arguments, in `document` or (when the request had
    // none) in `empty_arguments`, an empty object.
    JsonDocument empty_arguments{};
    const JsonDocument* arguments_document{nullptr};
    JsonRef arguments{};
    // prompts/get: the arguments object in `document`, when present.
    JsonRef prompt_arguments{};
    bool has_prompt_arguments{false};
    // The tool's or prompt's name, or the URI read.
    Utf8String name{};
    Shared<ToolBinding> tool{};
    Shared<ResourceBinding> resource{};
    Shared<PromptBinding> prompt{};
    Vector<TemplateParameter> parameters{};
    ClientIdentity client{};
    // A static literal: modern_protocol_version or a legacy one.
    TextView protocol_version{};
    bool modern{false};
    bool has_progress{false};
    Utf8String progress_token_json{};
    // The least severe LogLevel the client asked for, or -1 for none.
    i32 log_threshold{-1};
    usize slot{0};
    // The handler's progress so far (RequestView::progress is const: the
    // record is the handler's, one thread at a time).
    mutable double last_progress{0.0};
    mutable bool progress_sent{false};
};

struct InFlight final {
    bool used{false};
    Utf8String id_json{};
    Shared<CallRecord> call{};
};

// A modern subscriptions/listen stream.
struct Subscription final {
    bool used{false};
    Utf8String id_json{};
    bool tools{false};
    bool prompts{false};
    bool resources{false};
    Vector<Utf8String> uris{};
};

// ---- a reply under construction ----------------------------------------------------------

enum class ReplyOutcome : u8 {
    normal = 0,
    not_found = 1, // resources
    failed = 2,    // resources and prompts: -32603
};

struct ReplyRecord final {
    explicit ReplyRecord(const usize byte_limit) noexcept : limit(byte_limit), structured_writer(structured, byte_limit) {}
    ReplyRecord(const ReplyRecord&) = delete;
    ReplyRecord& operator=(const ReplyRecord&) = delete;

    usize limit;
    // Resources: the URI asked for, for contents given an empty URI.
    TextView default_uri{};
    // Content items (tools), contents (resources) or messages (prompts),
    // one JSON value each.
    Vector<Utf8String> items{};
    Utf8String scratch{};
    bool has_text_item{false};
    // ToolReply::fail.
    bool is_error{false};
    Utf8String error_item{};
    // ToolReply::structured.
    Utf8String structured{};
    JsonWriter structured_writer;
    bool structured_started{false};
    // PromptReply::description.
    Utf8String description{};
    bool has_description{false};
    ReplyOutcome outcome{ReplyOutcome::normal};
    Utf8String failure_message{};
    // The first failure while building (out of memory, the limit).
    Optional<ErrorRecord> trouble{};
};

// ---- the server ------------------------------------------------------------------------------

struct ServerState final {
    ServerState() noexcept = default;
    ServerState(const ServerState&) = delete;
    ServerState& operator=(const ServerState&) = delete;

    // Fixed at create.
    Utf8String name{};
    Utf8String version{};
    Utf8String title{};
    Utf8String instructions{};
    Utf8String model_meta_key{};
    ServerOptions options{};
    ServerEvents events{};

    // Guarded by `mutex`.
    Mutex mutex{};
    Vector<Shared<ToolBinding>> tools{};
    Vector<Shared<ResourceBinding>> resources{};
    Vector<Shared<PromptBinding>> prompts{};
    // By path (byte order): the order of skills/list and its cursors.
    Vector<Shared<SkillBinding>> skills{};
    Vector<InFlight> in_flight{};
    usize in_flight_count{0};
    Subscription subscriptions[subscription_capacity]{};
    ClientIdentity client{};
    // The negotiated legacy revision (a static literal), empty before an
    // initialize.
    TextView legacy_version{};
    i32 legacy_log_threshold{-1};
    Vector<Utf8String> legacy_subscriptions{};

    // Serving.
    Context serving{};
    Channel<Shared<CallRecord>, call_capacity> calls{};
    Channel<OutRecord, quick_capacity> quick{};
    Channel<OutRecord, reply_capacity> replies{};
    Channel<OutRecord, notice_capacity> notices{};
    TaskGroup handlers{};
    // Atomic flags: started once; wait() done; why serving ended (0xFF
    // while it has not; the first reason is kept).
    u8 started{0};
    u8 waited{0};
    u8 end_reason{0xFF};

    // The transport: two streams of a loop (the same stream twice for a
    // connection). Set by start before the input is resumed; read only
    // afterwards.
    io::Loop* loop{nullptr};
    io::StreamId input{};
    io::StreamId output{};
    // start(PipeReader, PipeWriter): the server's own loop and the blocking
    // edge over the pipes. Torn down by wait(), edge first. Optional because
    // neither type is assignable: start builds each in place (set()).
    Optional<io::LoopThread> own_loop{};
    Optional<io::BlockingEdge> own_edge{};
    // Atomic: 1 once start has set the transport.
    u8 transport_ready{0};
    // Atomic: the ThreadIdentity value of the thread in a stream event, so
    // send_reply knows the event thread (it must never wait).
    u64 event_thread{0};
    // Atomic: the input refused a message (quick had no room, or the
    // transport was not ready); the pump or start resumes it.
    u8 input_held{0};
    // Atomic: wait() is shutting down; every line goes to quick.
    u8 shutting_down{0};

    // The pump (server.cpp): pump_requests is the combiner's count; the rest
    // is the running pump's own.
    u32 pump_requests{0};
    OutRecord current{};
    usize current_offset{0};
    bool has_current{false};
    // The largest claim the output's loop accepted (halved on
    // refused_oversized); 0 before the first.
    usize chunk_limit{0};

    // Ends, guarded by end_mutex; end_changed is notified on each.
    Mutex end_mutex{};
    ConditionVariable end_changed{};
    bool stop_requested{false};
    // abort(): the flush after stop() ends at once, discarding.
    bool abort_requested{false};
    bool input_done{false};     // the input ended, failed or was closed
    bool output_broken{false};  // the output refused (closed or failed)
    bool input_gone{false};     // the input stream's ended event came
    bool output_gone{false};    // the output stream's ended event came
    bool all_sent{false};       // shutting down and the pump found nothing left
    // shut_down is draining own_edge (its writer writes the last replies);
    // abort() interrupts it while this holds.
    bool edge_draining{false};
    // Atomic: events.input_ended was called.
    u8 input_end_told{0};

    // Atomic counters (bump, counters()).
    ServerCounters counters{};
};

// ---- shared helpers ----------------------------------------------------------------------------

inline void bump(u64& counter) noexcept { static_cast<void>(__atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED)); }

// Records why serving ended, if nothing was recorded first.
void note_end(ServerState& state, ServeEnd reason) noexcept;

// Queues a line for the output and runs the pump. send_reply: on the event
// thread or while shutting down, `quick` (never waits; a full channel
// drops the line); elsewhere (handlers) `replies`, waiting for room until
// serving ends. send_notice: `notices`, dropping its oldest. A dropped
// response is counted in replies_discarded.
void send_reply(ServerState& state, Utf8String& line, bool response) noexcept;
void send_notice(ServerState& state, Utf8String& line) noexcept;

// server.cpp: moves queued lines into the output (any thread; never waits).
void pump(ServerState& state) noexcept;

// Frees an in-flight slot.
void release_slot(ServerState& state, usize slot) noexcept;

// protocol.cpp: one line from the input (without its line break), or the
// mark of a line past the message limit. On the event thread.
void handle_message(ServerState& state, View<char> line, bool oversized) noexcept;
// protocol.cpp: runs one queued call and sends its reply (or discards it).
void execute_call(ServerState& state, CallRecord& call) noexcept;
// protocol.cpp: the closing responses of open subscriptions, at shutdown.
void close_subscriptions(ServerState& state) noexcept;

enum class ListKind : u8 {
    tools = 0,
    prompts = 1,
    resources = 2,
};

// protocol.cpp: change notifications to subscriptions and a legacy client.
void broadcast_list_changed(ServerState& state, ListKind kind) noexcept;
void broadcast_resource_updated(ServerState& state, TextView uri) noexcept;
void broadcast_log(ServerState& state, LogLevel level, TextView text) noexcept;

// protocol.cpp: writes a request-scoped notification (progress, log).
void write_progress(const CallRecord& call, double progress, double total, TextView message) noexcept;
void write_request_log(const CallRecord& call, LogLevel level, TextView text) noexcept;

// The friend of the request and reply classes: builds them around records
// and calls the handlers (protocol.cpp).
class ServerAccess final {
public:
    static void call_tool(const ToolBinding& tool, const CallRecord& call, ReplyRecord& reply) noexcept;
    static void call_resource(const ResourceBinding& resource, const CallRecord& call, ReplyRecord& reply) noexcept;
    static void call_prompt(const PromptBinding& prompt, const CallRecord& call, ReplyRecord& reply) noexcept;
};

// Keeps the first failure of a reply under construction.
void note_trouble(ReplyRecord& reply, const OperationStatus& status) noexcept;

} // namespace stxlib::mcp::detail

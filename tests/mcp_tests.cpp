// Tests of stx_mcp (include/stxlib/mcp.hpp): a fake MCP client drives a
// real Server over two anonymous pipes, line by line, and checks every
// answer as JSON. Covered: server/discover; tools, resources (and
// templates) and prompts, listed and called; argument validation as a tool
// error; output schema failures; tool errors with codes and hints;
// JSON-RPC errors for unknown tools, unknown resources (modern and legacy
// codes), unsupported and missing protocol versions, missing client
// capabilities, malformed and oversized messages and unknown methods;
// progress (increasing only) and request logs; cancellation (no reply, the
// handler's context ends); subscriptions/listen (acknowledgement, tagged
// notifications, the closing response at shutdown); the legacy era
// (initialize, ping, logging/setLevel, resources/subscribe, untagged
// list_changed); shutdown on end of input and on stop(); a client that
// stops reading (backpressure, a responsive server, a shutdown that
// completes: B2 of the blocking-wait sweep); stop() flushing what is queued
// to a client that reads, and abort() not held by one that does not; a
// server on streams of a loop the program owns; bind refusals; the skills
// extension (SEP-2640: the capability, skills/list paging, skills/get,
// resources/directory/read, the manifest complete and every digest and size
// matching the bytes read, SKILL.md's frontmatter agreeing with the entry,
// and bind_skill's refusals); and the JSON Schema subset itself
// (src/mcp/schema.hpp).

#include "stxlib/hash.hpp"
#include "stxlib/mcp.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "mcp/schema.hpp"

#include "test_support.hpp"

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

namespace {

using stxlib::Byte;
using stxlib::ContextEnd;
using stxlib::Duration;
using stxlib::ErrorKind;
using stxlib::i64;
using stxlib::IntervalTime;
using stxlib::JsonDocument;
using stxlib::JsonKind;
using stxlib::JsonRef;
using stxlib::JsonWriter;
using stxlib::MutableView;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::Optional;
using stxlib::PipePair;
using stxlib::PipeRead;
using stxlib::TextView;
using stxlib::Utf8String;
using stxlib::usize;
using stxlib::View;
using stxlib::mcp::ClientIdentity;
using stxlib::mcp::LogLevel;
using stxlib::mcp::PromptArgument;
using stxlib::mcp::PromptReply;
using stxlib::mcp::PromptRequest;
using stxlib::mcp::PromptSpec;
using stxlib::mcp::ResourceReply;
using stxlib::mcp::ResourceRequest;
using stxlib::mcp::ResourceSpec;
using stxlib::mcp::ResourceTemplateSpec;
using stxlib::mcp::ServeEnd;
using stxlib::mcp::Server;
using stxlib::mcp::ServerEvents;
using stxlib::mcp::ServerIdentity;
using stxlib::mcp::ServerOptions;
using stxlib::mcp::SkillFile;
using stxlib::mcp::SkillMetadata;
using stxlib::mcp::SkillSpec;
using stxlib::mcp::ToolReply;
using stxlib::mcp::ToolRequest;
using stxlib::mcp::ToolSpec;

// ---- text and JSON helpers ----------------------------------------------------------

TextView view_of(const std::string& text) {
    OperationResult<TextView> checked = stxlib::validate_utf8(text.data(), text.size());
    CHECK(checked.succeeded());
    if (checked.failed()) return TextView();
    return *checked.value();
}

std::string text_of(const TextView text) { return std::string(text.data(), text.count()); }

// A value by path: members and array positions separated by '|' (MCP's
// keys hold '/').
Optional<JsonRef> at(const JsonDocument& document, const std::string& path) {
    JsonRef current = document.root();
    usize start = 0;
    while (start <= path.size() && !path.empty()) {
        usize end = path.find('|', start);
        if (end == std::string::npos) end = path.size();
        const std::string step = path.substr(start, end - start);
        Optional<JsonRef> next = Optional<JsonRef>::none();
        if (document.is(current, JsonKind::array)) {
            next = document.element(current, static_cast<usize>(std::stoul(step)));
        } else {
            next = document.member(current, view_of(step));
        }
        if (next.absent()) return next;
        current = *next.value();
        start = end + 1;
        if (end == path.size()) break;
    }
    return Optional<JsonRef>::of(current);
}

bool has(const JsonDocument& document, const std::string& path) { return at(document, path).present(); }

std::string text_at(const JsonDocument& document, const std::string& path) {
    const Optional<JsonRef> found = at(document, path);
    if (found.absent()) return "<absent>";
    return text_of(document.text(*found.value()).value_or(TextView("<not text>")));
}

i64 integer_at(const JsonDocument& document, const std::string& path) {
    const Optional<JsonRef> found = at(document, path);
    if (found.absent()) return -999999;
    return document.whole_integer(*found.value()).value_or(-999998);
}

bool boolean_at(const JsonDocument& document, const std::string& path) {
    const Optional<JsonRef> found = at(document, path);
    if (found.absent()) return false;
    return document.boolean(*found.value()).value_or(false);
}

usize count_at(const JsonDocument& document, const std::string& path) {
    const Optional<JsonRef> found = at(document, path);
    if (found.absent()) return 999;
    return document.child_count(*found.value());
}

bool contains(const std::string& text, const char* const piece) { return text.find(piece) != std::string::npos; }

ErrorKind kind_of(const OperationStatus& status) {
    if (status.succeeded()) return static_cast<ErrorKind>(0);
    return (*status.error()).kind();
}

const char* const modern_meta_core = R"("io.modelcontextprotocol/protocolVersion":"2026-07-28",)"
                                     R"("io.modelcontextprotocol/clientCapabilities":{},)"
                                     R"("io.modelcontextprotocol/clientInfo":{"name":"fake","version":"1.0"})";

// A modern request: `params` are the members after _meta (may be empty);
// `meta_extra` are extra _meta members (may be empty).
std::string modern(const std::string& id, const char* const method, const std::string& params,
                   const std::string& meta_extra = "") {
    std::string line = R"({"jsonrpc":"2.0","id":)" + id + R"(,"method":")" + method + R"(","params":{"_meta":{)";
    line += modern_meta_core;
    if (!meta_extra.empty()) line += "," + meta_extra;
    line += "}";
    if (!params.empty()) line += "," + params;
    line += "}}";
    return line;
}

std::string legacy(const std::string& id, const char* const method, const std::string& params) {
    std::string line = R"({"jsonrpc":"2.0","id":)" + id + R"(,"method":")" + method + R"(")";
    if (!params.empty()) line += R"(,"params":{)" + params + "}";
    line += "}";
    return line;
}

// ---- the program under test ----------------------------------------------------------

struct Fixture final {
    std::atomic<int> client_seen{0};
    std::atomic<int> input_ended{0};
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::atomic<bool> slow_started{false};
    std::atomic<bool> slow_finished{false};
    std::atomic<int> slow_end{-1};
};

void on_client(void* const context, const ClientIdentity& client) noexcept {
    static_cast<void>(client);
    (*static_cast<Fixture*>(context)).client_seen.fetch_add(1);
}

void on_input_ended(void* const context) noexcept { (*static_cast<Fixture*>(context)).input_ended.fetch_add(1); }

void on_started(void* const context, const stxlib::mcp::RequestKind kind, const TextView name) noexcept {
    static_cast<void>(kind);
    static_cast<void>(name);
    (*static_cast<Fixture*>(context)).started.fetch_add(1);
}

void on_finished(void* const context, const stxlib::mcp::RequestKind kind, const TextView name) noexcept {
    static_cast<void>(kind);
    static_cast<void>(name);
    (*static_cast<Fixture*>(context)).finished.fetch_add(1);
}

void echo_tool(void* const binding, const ToolRequest& request, ToolReply& reply) noexcept {
    static_cast<void>(binding);
    const TextView text = request.text("text").value_or(TextView());
    JsonWriter& out = reply.structured();
    out.begin_object();
    out.member_string("echoed", text);
    out.end_object();
}

void broken_tool(void* const binding, const ToolRequest& request, ToolReply& reply) noexcept {
    static_cast<void>(binding);
    static_cast<void>(request);
    JsonWriter& out = reply.structured();
    out.begin_object();
    out.member_string("count", "many"); // the output schema says integer
    out.end_object();
}

void failing_tool(void* const binding, const ToolRequest& request, ToolReply& reply) noexcept {
    static_cast<void>(binding);
    static_cast<void>(request);
    reply.text("kept after the error");
    reply.fail("not_found", "no such window", "call list_windows first");
}

void plain_tool(void* const binding, const ToolRequest& request, ToolReply& reply) noexcept {
    static_cast<void>(binding);
    request.log(LogLevel::info, "note");
    reply.text("hi");
    const Byte png[] = {0x89, 'P', 'N', 'G'};
    reply.image(View<Byte>(png), "image/png");
    reply.resource_link("gui://about", "about", "text/plain");
}

void slow_tool(void* const binding, const ToolRequest& request, ToolReply& reply) noexcept {
    Fixture& fixture = *static_cast<Fixture*>(binding);
    request.progress(1.0, 2.0, "half");
    request.progress(0.5, 2.0, "not above the last: dropped");
    fixture.slow_started.store(true);
    const IntervalTime limit = IntervalTime::now().after(Duration::seconds(10));
    while (!request.context().done() && IntervalTime::now() < limit) stxlib::sleep_for(Duration::milliseconds(2));
    fixture.slow_end.store(static_cast<int>(request.context().end()));
    reply.text("too late");
    fixture.slow_finished.store(true);
}

void about_resource(void* const binding, const ResourceRequest& request, ResourceReply& reply) noexcept {
    static_cast<void>(binding);
    static_cast<void>(request);
    reply.text("", "text/plain", "about this program");
}

void outline_resource(void* const binding, const ResourceRequest& request, ResourceReply& reply) noexcept {
    static_cast<void>(binding);
    const TextView window = request.parameter("window").value_or(TextView());
    if (window == TextView("missing")) {
        reply.not_found();
        return;
    }
    Utf8String text;
    static_cast<void>(text.assign("outline of "));
    static_cast<void>(text.append(window));
    reply.text(request.uri(), "text/plain", text.view());
}

void summarize_prompt(void* const binding, const PromptRequest& request, PromptReply& reply) noexcept {
    static_cast<void>(binding);
    Utf8String text;
    static_cast<void>(text.assign("Summarize "));
    static_cast<void>(text.append(request.argument("topic").value_or(TextView())));
    reply.user_text(text.view());
    reply.assistant_text("Certainly.");
}

constexpr TextView echo_input = R"({"type":"object","properties":{"text":{"type":"string","minLength":1}},)"
                                R"("required":["text"],"additionalProperties":false})";
constexpr TextView echo_output = R"({"type":"object","properties":{"echoed":{"type":"string"}},"required":["echoed"]})";
constexpr TextView count_output = R"({"type":"object","properties":{"count":{"type":"integer"}},"required":["count"]})";

void bind_everything(Server& server, Fixture& fixture) {
    ToolSpec echo;
    echo.name = "echo";
    echo.title = "Echo";
    echo.description = "Returns its text.";
    echo.input_schema = echo_input;
    echo.output_schema = echo_output;
    echo.annotations.read_only = true;
    echo.annotations.idempotent = true;
    CHECK(server.bind_tool(echo, &echo_tool, &fixture).succeeded());
    ToolSpec broken;
    broken.name = "broken";
    broken.output_schema = count_output;
    CHECK(server.bind_tool(broken, &broken_tool, &fixture).succeeded());
    ToolSpec failing;
    failing.name = "fails";
    CHECK(server.bind_tool(failing, &failing_tool, &fixture).succeeded());
    ToolSpec plain;
    plain.name = "plain";
    CHECK(server.bind_tool(plain, &plain_tool, &fixture).succeeded());
    ToolSpec slow;
    slow.name = "slow";
    slow.annotations.destructive = true;
    CHECK(server.bind_tool(slow, &slow_tool, &fixture).succeeded());

    ResourceSpec about;
    about.uri = "gui://about";
    about.name = "about";
    about.mime_type = "text/plain";
    CHECK(server.bind_resource(about, &about_resource, &fixture).succeeded());
    ResourceTemplateSpec outline;
    outline.uri_template = "gui://window/{window}/outline";
    outline.name = "outline";
    CHECK(server.bind_resource_template(outline, &outline_resource, &fixture).succeeded());

    static const PromptArgument arguments[] = {{"topic", "What to summarize", true}};
    PromptSpec summarize;
    summarize.name = "summarize";
    summarize.description = "Summarize a topic";
    summarize.arguments = View<PromptArgument>(arguments);
    CHECK(server.bind_prompt(summarize, &summarize_prompt, &fixture).succeeded());
}

// ---- the fake client ---------------------------------------------------------------------

struct Client final {
    Server server{};
    stxlib::PipeWriter to_server{};
    stxlib::PipeReader from_server{};
    std::string pending{};
    bool ended{false};
};

bool open_client(Client& client, Fixture& fixture, const usize message_limit, const usize page_entries = 64) {
    ServerIdentity identity;
    identity.name = "app.example.fixture";
    identity.version = "1.2.3";
    identity.title = "Fixture";
    identity.instructions = "Use echo to echo.";
    ServerOptions options;
    options.message_limit = message_limit;
    options.handler_tasks = 3;
    options.page_entries = page_entries;
    ServerEvents events;
    events.context = &fixture;
    events.client_seen = &on_client;
    events.input_ended = &on_input_ended;
    events.request_started = &on_started;
    events.request_finished = &on_finished;
    OperationResult<Server> created = Server::create(identity, options, events);
    CHECK(created.succeeded());
    if (created.failed()) return false;
    client.server = static_cast<OperationResult<Server>&&>(created).take_value();
    bind_everything(client.server, fixture);
    OperationResult<PipePair> inbound = stxlib::create_pipe();
    OperationResult<PipePair> outbound = stxlib::create_pipe();
    CHECK(inbound.succeeded() && outbound.succeeded());
    if (inbound.failed() || outbound.failed()) return false;
    PipePair in = static_cast<OperationResult<PipePair>&&>(inbound).take_value();
    PipePair out = static_cast<OperationResult<PipePair>&&>(outbound).take_value();
    client.to_server = static_cast<stxlib::PipeWriter&&>(in.writer);
    client.from_server = static_cast<stxlib::PipeReader&&>(out.reader);
    const OperationStatus started = client.server.start(static_cast<stxlib::PipeReader&&>(in.reader),
                                                        static_cast<stxlib::PipeWriter&&>(out.writer));
    CHECK(started.succeeded());
    CHECK(client.server.started());
    return started.succeeded();
}

void send_line(Client& client, const std::string& line) {
    const std::string framed = line + "\n";
    const OperationStatus written =
        client.to_server.write_all(View<Byte>(reinterpret_cast<const Byte*>(framed.data()), framed.size()));
    CHECK(written.succeeded());
}

// The next line from the server, or "" at the end of its output.
std::string read_line(Client& client) {
    for (;;) {
        const usize newline = client.pending.find('\n');
        if (newline != std::string::npos) {
            const std::string line = client.pending.substr(0, newline);
            client.pending.erase(0, newline + 1);
            return line;
        }
        if (client.ended) return "";
        Byte buffer[4096];
        OperationResult<PipeRead> got = client.from_server.read(MutableView<Byte>(buffer));
        if (got.failed() || (*got.value()).is_end()) {
            client.ended = true;
            continue;
        }
        client.pending.append(reinterpret_cast<const char*>(buffer), *(*got.value()).byte_count());
    }
}

JsonDocument read_message(Client& client) {
    const std::string line = read_line(client);
    CHECK(!line.empty());
    CHECK(line.find('\n') == std::string::npos);
    OperationResult<JsonDocument> parsed = JsonDocument::parse(view_of(line));
    CHECK(parsed.succeeded());
    if (parsed.failed()) {
        std::fprintf(stderr, "unreadable line: %s\n", line.c_str());
        return JsonDocument();
    }
    return static_cast<OperationResult<JsonDocument>&&>(parsed).take_value();
}

JsonDocument exchange_line(Client& client, const std::string& line) {
    send_line(client, line);
    return read_message(client);
}

// ---- the modern era --------------------------------------------------------------------------

void discover_and_list(Client& client) {
    const JsonDocument discovered = exchange_line(client, modern("1", "server/discover", ""));
    CHECK(text_at(discovered, "jsonrpc") == "2.0");
    CHECK(integer_at(discovered, "id") == 1);
    CHECK(text_at(discovered, "result|supportedVersions|0") == "2026-07-28");
    CHECK(text_at(discovered, "result|resultType") == "complete");
    CHECK(text_at(discovered, "result|_meta|io.modelcontextprotocol/serverInfo|name") == "app.example.fixture");
    CHECK(text_at(discovered, "result|_meta|io.modelcontextprotocol/serverInfo|version") == "1.2.3");
    CHECK(text_at(discovered, "result|instructions") == "Use echo to echo.");
    CHECK(integer_at(discovered, "result|ttlMs") == 0);
    CHECK(text_at(discovered, "result|cacheScope") == "private");
    CHECK(boolean_at(discovered, "result|capabilities|tools|listChanged"));

    const JsonDocument tools = exchange_line(client, modern("\"two\"", "tools/list", ""));
    CHECK(text_at(tools, "id") == "two");
    CHECK(count_at(tools, "result|tools") == 5);
    // Bindings keep their order until an unbind.
    CHECK(text_at(tools, "result|tools|0|name") == "echo");
    CHECK(text_at(tools, "result|tools|0|title") == "Echo");
    CHECK(text_at(tools, "result|tools|0|inputSchema|type") == "object");
    CHECK(text_at(tools, "result|tools|0|outputSchema|required|0") == "echoed");
    CHECK(boolean_at(tools, "result|tools|0|annotations|readOnlyHint"));
    CHECK(has(tools, "result|tools|0|annotations|destructiveHint"));
    CHECK(!boolean_at(tools, "result|tools|0|annotations|destructiveHint"));
    CHECK(!boolean_at(tools, "result|tools|0|annotations|openWorldHint"));
    // A tool without a declared input schema takes no arguments.
    CHECK(text_at(tools, "result|tools|2|name") == "fails");
    CHECK(has(tools, "result|tools|2|inputSchema|additionalProperties"));
    CHECK(!boolean_at(tools, "result|tools|2|inputSchema|additionalProperties"));
    CHECK(boolean_at(tools, "result|tools|4|annotations|destructiveHint"));
    CHECK(has(tools, "result|ttlMs"));

    const JsonDocument resources = exchange_line(client, modern("3", "resources/list", ""));
    CHECK(count_at(resources, "result|resources") == 1);
    CHECK(text_at(resources, "result|resources|0|uri") == "gui://about");
    CHECK(text_at(resources, "result|resources|0|mimeType") == "text/plain");
    const JsonDocument templates = exchange_line(client, modern("4", "resources/templates/list", ""));
    CHECK(count_at(templates, "result|resourceTemplates") == 1);
    CHECK(text_at(templates, "result|resourceTemplates|0|uriTemplate") == "gui://window/{window}/outline");
    const JsonDocument prompts = exchange_line(client, modern("5", "prompts/list", ""));
    CHECK(text_at(prompts, "result|prompts|0|name") == "summarize");
    CHECK(text_at(prompts, "result|prompts|0|arguments|0|name") == "topic");
    CHECK(boolean_at(prompts, "result|prompts|0|arguments|0|required"));
    const JsonDocument paged = exchange_line(client, modern("6", "tools/list", R"("cursor":"anything")"));
    CHECK(integer_at(paged, "error|code") == -32602);
}

void tool_calls(Client& client) {
    const JsonDocument echoed = exchange_line(client, modern("10", "tools/call", R"("name":"echo","arguments":{"text":"hi"})"));
    CHECK(text_at(echoed, "result|structuredContent|echoed") == "hi");
    CHECK(text_at(echoed, "result|content|0|type") == "text");
    CHECK(text_at(echoed, "result|content|0|text") == R"({"echoed":"hi"})");
    CHECK(!has(echoed, "result|isError"));
    CHECK(text_at(echoed, "result|resultType") == "complete");

    const JsonDocument missing = exchange_line(client, modern("11", "tools/call", R"("name":"echo","arguments":{})"));
    CHECK(boolean_at(missing, "result|isError"));
    const std::string missing_text = text_at(missing, "result|content|0|text");
    CHECK(contains(missing_text, "invalid_arguments"));
    CHECK(contains(missing_text, "text"));
    CHECK(contains(missing_text, "hint"));

    const JsonDocument extra =
        exchange_line(client, modern("12", "tools/call", R"("name":"echo","arguments":{"text":"hi","more":1})"));
    CHECK(boolean_at(extra, "result|isError"));
    CHECK(contains(text_at(extra, "result|content|0|text"), "/more"));

    const JsonDocument wrong_kind = exchange_line(client, modern("13", "tools/call", R"("name":"echo","arguments":{"text":5})"));
    CHECK(boolean_at(wrong_kind, "result|isError"));
    CHECK(contains(text_at(wrong_kind, "result|content|0|text"), "expected string"));

    const JsonDocument empty_text = exchange_line(client, modern("14", "tools/call", R"("name":"echo","arguments":{"text":""})"));
    CHECK(boolean_at(empty_text, "result|isError"));

    const JsonDocument unknown = exchange_line(client, modern("15", "tools/call", R"("name":"nope")"));
    CHECK(integer_at(unknown, "error|code") == -32602);
    CHECK(integer_at(unknown, "id") == 15);

    const JsonDocument broken = exchange_line(client, modern("16", "tools/call", R"("name":"broken")"));
    CHECK(boolean_at(broken, "result|isError"));
    CHECK(contains(text_at(broken, "result|content|0|text"), "internal_failure"));
    CHECK(!has(broken, "result|structuredContent"));

    const JsonDocument failed = exchange_line(client, modern("17", "tools/call", R"("name":"fails")"));
    CHECK(boolean_at(failed, "result|isError"));
    const std::string failure_text = text_at(failed, "result|content|0|text");
    CHECK(contains(failure_text, R"("error":"not_found")"));
    CHECK(contains(failure_text, "no such window"));
    CHECK(contains(failure_text, "call list_windows first"));
    CHECK(text_at(failed, "result|content|1|text") == "kept after the error");

    const JsonDocument plain = exchange_line(client, modern("18", "tools/call", R"("name":"plain")"));
    CHECK(count_at(plain, "result|content") == 3);
    CHECK(text_at(plain, "result|content|1|type") == "image");
    CHECK(text_at(plain, "result|content|1|data") == "iVBORw==");
    CHECK(text_at(plain, "result|content|2|type") == "resource_link");
    CHECK(!has(plain, "result|structuredContent"));

    // With a log level, the handler's message precedes its response.
    send_line(client, modern("19", "tools/call", R"("name":"plain")", R"("io.modelcontextprotocol/logLevel":"debug")"));
    const JsonDocument note = read_message(client);
    CHECK(text_at(note, "method") == "notifications/message");
    CHECK(text_at(note, "params|level") == "info");
    CHECK(text_at(note, "params|data") == "note");
    const JsonDocument after_note = read_message(client);
    CHECK(integer_at(after_note, "id") == 19);

    const stxlib::mcp::ServerCounters counters = client.server.counters();
    CHECK(counters.argument_failures == 4);
    CHECK(counters.output_schema_failures == 1);
}

void reads_and_prompts(Client& client) {
    const JsonDocument about = exchange_line(client, modern("20", "resources/read", R"("uri":"gui://about")"));
    CHECK(text_at(about, "result|contents|0|uri") == "gui://about"); // filled in from the request
    CHECK(text_at(about, "result|contents|0|text") == "about this program");
    CHECK(has(about, "result|ttlMs"));
    const JsonDocument outline = exchange_line(client, modern("21", "resources/read", R"("uri":"gui://window/main/outline")"));
    CHECK(text_at(outline, "result|contents|0|text") == "outline of main");
    const JsonDocument nothing = exchange_line(client, modern("22", "resources/read", R"("uri":"gui://nothing")"));
    CHECK(integer_at(nothing, "error|code") == -32602);
    CHECK(text_at(nothing, "error|data|uri") == "gui://nothing");
    const JsonDocument gone = exchange_line(client, modern("23", "resources/read", R"("uri":"gui://window/missing/outline")"));
    CHECK(integer_at(gone, "error|code") == -32602);
    const JsonDocument nested = exchange_line(client, modern("24", "resources/read", R"("uri":"gui://window/a/b/outline")"));
    CHECK(integer_at(nested, "error|code") == -32602); // a parameter never spans a '/'

    const JsonDocument prompt =
        exchange_line(client, modern("25", "prompts/get", R"("name":"summarize","arguments":{"topic":"pipes"})"));
    CHECK(text_at(prompt, "result|description") == "Summarize a topic");
    CHECK(text_at(prompt, "result|messages|0|role") == "user");
    CHECK(text_at(prompt, "result|messages|0|content|text") == "Summarize pipes");
    CHECK(text_at(prompt, "result|messages|1|role") == "assistant");
    const JsonDocument no_topic = exchange_line(client, modern("26", "prompts/get", R"("name":"summarize")"));
    CHECK(integer_at(no_topic, "error|code") == -32602);
    const JsonDocument no_prompt = exchange_line(client, modern("27", "prompts/get", R"("name":"other")"));
    CHECK(integer_at(no_prompt, "error|code") == -32602);
}

void protocol_errors(Client& client) {
    const std::string wrong_version = R"({"jsonrpc":"2.0","id":30,"method":"tools/list","params":{"_meta":{)"
                                      R"("io.modelcontextprotocol/protocolVersion":"1999-01-01",)"
                                      R"("io.modelcontextprotocol/clientCapabilities":{}}}})";
    const JsonDocument unsupported = exchange_line(client, wrong_version);
    CHECK(integer_at(unsupported, "error|code") == -32022);
    CHECK(text_at(unsupported, "error|data|requested") == "1999-01-01");
    CHECK(text_at(unsupported, "error|data|supported|0") == "2026-07-28");

    const JsonDocument no_meta = exchange_line(client, R"({"jsonrpc":"2.0","id":31,"method":"tools/list"})");
    CHECK(integer_at(no_meta, "error|code") == -32602);
    CHECK(has(no_meta, "error|data|supported"));

    const std::string no_capabilities = R"({"jsonrpc":"2.0","id":32,"method":"tools/list","params":{"_meta":{)"
                                        R"("io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})";
    CHECK(integer_at(exchange_line(client, no_capabilities), "error|code") == -32602);

    const JsonDocument unparsable = exchange_line(client, "{not json");
    CHECK(integer_at(unparsable, "error|code") == -32700);
    const Optional<JsonRef> null_id = at(unparsable, "id");
    CHECK(null_id.present() && unparsable.is(*null_id.value(), JsonKind::null_value));

    CHECK(integer_at(exchange_line(client, "[1,2]"), "error|code") == -32600);
    CHECK(integer_at(exchange_line(client, R"({"jsonrpc":"1.0","id":33,"method":"tools/list"})"), "error|code") == -32600);
    CHECK(integer_at(exchange_line(client, R"({"jsonrpc":"2.0","id":1.5,"method":"tools/list"})"), "error|code") == -32600);
    CHECK(integer_at(exchange_line(client, R"({"jsonrpc":"2.0","id":34})"), "error|code") == -32600);
    CHECK(integer_at(exchange_line(client, modern("35", "nope/nope", "")), "error|code") == -32601);
    CHECK(integer_at(exchange_line(client, modern("36", "ping", "")), "error|code") == -32601); // removed in 2026-07-28

    // A line past the message limit is refused, and the stream goes on.
    const std::string huge = R"({"jsonrpc":"2.0","id":37,"method":"tools/list","pad":")" + std::string(20000, 'x') + "\"}";
    const JsonDocument oversized = exchange_line(client, huge);
    CHECK(integer_at(oversized, "error|code") == -32600);
    const JsonDocument after = exchange_line(client, modern("38", "server/discover", ""));
    CHECK(integer_at(after, "id") == 38);
    CHECK(client.server.counters().oversized_messages == 1);
    CHECK(client.server.counters().parse_errors == 1);

    // Notifications get no answer; a response from the client is ignored.
    send_line(client, R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    send_line(client, R"({"jsonrpc":"2.0","id":99,"result":{}})");
    const JsonDocument next = exchange_line(client, modern("39", "server/discover", ""));
    CHECK(integer_at(next, "id") == 39);
}

void wait_for(const std::atomic<bool>& flag) {
    const IntervalTime limit = IntervalTime::now().after(Duration::seconds(10));
    while (!flag.load() && IntervalTime::now() < limit) stxlib::sleep_for(Duration::milliseconds(2));
}

void cancellation(Client& client, Fixture& fixture) {
    send_line(client, modern("60", "tools/call", R"("name":"slow")", R"("progressToken":"p1")"));
    const JsonDocument progress = read_message(client);
    CHECK(text_at(progress, "method") == "notifications/progress");
    CHECK(text_at(progress, "params|progressToken") == "p1");
    CHECK(integer_at(progress, "params|progress") == 1);
    CHECK(integer_at(progress, "params|total") == 2);
    CHECK(text_at(progress, "params|message") == "half");
    wait_for(fixture.slow_started);
    send_line(client, R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":60,"reason":"enough"}})");
    wait_for(fixture.slow_finished);
    CHECK(fixture.slow_end.load() == static_cast<int>(ContextEnd::cancelled));
    // No reply for 60 (and no second progress): the next line answers 61.
    const JsonDocument next = exchange_line(client, modern("61", "server/discover", ""));
    CHECK(integer_at(next, "id") == 61);
    const stxlib::mcp::ServerCounters counters = client.server.counters();
    CHECK(counters.cancellations == 1);
    CHECK(counters.replies_discarded >= 1);
}

void subscriptions(Client& client) {
    send_line(client, modern("50", "subscriptions/listen",
                             R"("notifications":{"toolsListChanged":true,"resourceSubscriptions":["gui://about"]})"));
    const JsonDocument acknowledged = read_message(client);
    CHECK(text_at(acknowledged, "method") == "notifications/subscriptions/acknowledged");
    CHECK(integer_at(acknowledged, "params|_meta|io.modelcontextprotocol/subscriptionId") == 50);
    CHECK(boolean_at(acknowledged, "params|notifications|toolsListChanged"));
    CHECK(!boolean_at(acknowledged, "params|notifications|promptsListChanged"));
    CHECK(text_at(acknowledged, "params|notifications|resourceSubscriptions|0") == "gui://about");

    client.server.notify_tools_changed();
    const JsonDocument changed = read_message(client);
    CHECK(text_at(changed, "method") == "notifications/tools/list_changed");
    CHECK(integer_at(changed, "params|_meta|io.modelcontextprotocol/subscriptionId") == 50);

    client.server.notify_resource_updated("gui://about");
    const JsonDocument updated = read_message(client);
    CHECK(text_at(updated, "method") == "notifications/resources/updated");
    CHECK(text_at(updated, "params|uri") == "gui://about");
    CHECK(integer_at(updated, "params|_meta|io.modelcontextprotocol/subscriptionId") == 50);

    // Not subscribed: nothing is sent.
    client.server.notify_prompts_changed();
    client.server.notify_resource_updated("gui://other");
    client.server.log(LogLevel::emergency, "modern clients get logs only through requests");
    const JsonDocument next = exchange_line(client, modern("51", "server/discover", ""));
    CHECK(integer_at(next, "id") == 51);

    // Binding a tool notifies by itself.
    ToolSpec late;
    late.name = "late";
    Fixture unused;
    CHECK(client.server.bind_tool(late, &echo_tool, &unused).succeeded());
    const JsonDocument bound = read_message(client);
    CHECK(text_at(bound, "method") == "notifications/tools/list_changed");
    CHECK(client.server.unbind_tool("late").succeeded());
    const JsonDocument unbound = read_message(client);
    CHECK(text_at(unbound, "method") == "notifications/tools/list_changed");

    // An id in use by an open subscription is refused.
    const JsonDocument duplicate = exchange_line(client, modern("50", "tools/call", R"("name":"echo","arguments":{"text":"x"})"));
    CHECK(integer_at(duplicate, "error|code") == -32600);
}

void modern_session() {
    Fixture fixture;
    Client client;
    if (!open_client(client, fixture, 16 * 1024)) return;
    discover_and_list(client);
    tool_calls(client);
    reads_and_prompts(client);
    protocol_errors(client);
    cancellation(client, fixture);
    subscriptions(client);
    CHECK(fixture.client_seen.load() == 1);
    const ClientIdentity seen = client.server.client();
    CHECK(text_of(seen.name()) == "fake");
    CHECK(text_of(seen.version()) == "1.0");
    CHECK(fixture.started.load() > 0);

    // The client closes its output: serving ends, the open subscription
    // gets its closing response, and the output ends.
    client.to_server.close();
    CHECK(client.server.wait() == ServeEnd::input_ended);
    CHECK(client.server.wait() == ServeEnd::input_ended); // a second call returns the same
    CHECK(fixture.input_ended.load() == 1);
    CHECK(fixture.started.load() == fixture.finished.load());
    const JsonDocument closing = read_message(client);
    CHECK(integer_at(closing, "id") == 50);
    CHECK(text_at(closing, "result|resultType") == "complete");
    CHECK(integer_at(closing, "result|_meta|io.modelcontextprotocol/subscriptionId") == 50);
    CHECK(read_line(client).empty());
    CHECK(client.ended);
}

// ---- the legacy era -------------------------------------------------------------------------------

void legacy_session() {
    Fixture fixture;
    Client client;
    if (!open_client(client, fixture, 16 * 1024)) return;
    const JsonDocument early = exchange_line(client, legacy("1", "tools/list", ""));
    CHECK(integer_at(early, "error|code") == -32602);

    const JsonDocument initialized = exchange_line(
        client, legacy("2", "initialize",
                       R"("protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"old","version":"2"})"));
    CHECK(text_at(initialized, "result|protocolVersion") == "2025-06-18");
    CHECK(text_at(initialized, "result|serverInfo|name") == "app.example.fixture");
    CHECK(boolean_at(initialized, "result|capabilities|resources|subscribe"));
    CHECK(!has(initialized, "result|resultType"));
    const ClientIdentity seen = client.server.client();
    CHECK(text_of(seen.name()) == "old");
    send_line(client, R"({"jsonrpc":"2.0","method":"notifications/initialized"})");

    const JsonDocument pong = exchange_line(client, legacy("3", "ping", ""));
    CHECK(has(pong, "result"));
    CHECK(count_at(pong, "result") == 0);
    const JsonDocument tools = exchange_line(client, legacy("4", "tools/list", ""));
    CHECK(count_at(tools, "result|tools") == 5);
    CHECK(!has(tools, "result|ttlMs"));
    CHECK(!has(tools, "result|resultType"));

    client.server.notify_tools_changed();
    const JsonDocument changed = read_message(client);
    CHECK(text_at(changed, "method") == "notifications/tools/list_changed");
    CHECK(!has(changed, "params|_meta"));

    CHECK(has(exchange_line(client, legacy("5", "logging/setLevel", R"("level":"warning")")), "result"));
    CHECK(integer_at(exchange_line(client, legacy("6", "logging/setLevel", R"("level":"loud")")), "error|code") == -32602);
    client.server.log(LogLevel::info, "below the level");
    client.server.log(LogLevel::error, "bad");
    const JsonDocument logged = read_message(client);
    CHECK(text_at(logged, "method") == "notifications/message");
    CHECK(text_at(logged, "params|level") == "error");
    CHECK(text_at(logged, "params|data") == "bad");

    CHECK(has(exchange_line(client, legacy("7", "resources/subscribe", R"("uri":"gui://about")")), "result"));
    client.server.notify_resource_updated("gui://about");
    const JsonDocument updated = read_message(client);
    CHECK(text_at(updated, "method") == "notifications/resources/updated");
    CHECK(text_at(updated, "params|uri") == "gui://about");
    CHECK(has(exchange_line(client, legacy("8", "resources/unsubscribe", R"("uri":"gui://about")")), "result"));
    client.server.notify_resource_updated("gui://about");

    const JsonDocument missing = exchange_line(client, legacy("9", "resources/read", R"("uri":"gui://nothing")"));
    CHECK(integer_at(missing, "error|code") == -32002); // the legacy code
    const JsonDocument echoed = exchange_line(client, legacy("10", "tools/call", R"("name":"echo","arguments":{"text":"old"})"));
    CHECK(text_at(echoed, "result|structuredContent|echoed") == "old");
    CHECK(!has(echoed, "result|resultType"));

    const JsonDocument newest =
        exchange_line(client, legacy("11", "initialize", R"("protocolVersion":"2099-01-01","capabilities":{})"));
    CHECK(text_at(newest, "result|protocolVersion") == text_of(stxlib::mcp::legacy_protocol_version(0)));
    CHECK(integer_at(exchange_line(client, legacy("12", "subscriptions/listen", "")), "error|code") == -32601);

    // stop(): serving ends with the input still open; the blocking edge's
    // read is cancelled and joined, the output ends.
    client.server.stop();
    CHECK(client.server.wait() == ServeEnd::stopped);
    CHECK(read_line(client).empty());
    CHECK(fixture.input_ended.load() == 0);
    client.to_server.close();
}


// ---- a client that stops reading (B2) ----------------------------------------------------------

struct Flood final {
    Client* client{nullptr};
    std::atomic<int> sent{0};
    std::atomic<bool> failed{false};
};

constexpr int flood_requests = 4000;

// Writes requests until all are sent or the write fails (the server closed
// its input at shutdown). Blocks in the write while the server pushes back.
void flood_entry(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Flood& flood = *static_cast<Flood*>(context);
    for (int index = 0; index < flood_requests; ++index) {
        const std::string framed = modern(std::to_string(1000 + index), "server/discover", "") + "\n";
        const OperationStatus written = (*flood.client).to_server.write_all(
            View<Byte>(reinterpret_cast<const Byte*>(framed.data()), framed.size()));
        if (written.failed()) {
            flood.failed.store(true);
            return;
        }
        flood.sent.fetch_add(1);
    }
}

// A wait's bound is progress, not time. It fails, naming what it waited
// for, after no_progress_limit with nothing changing: none of the server's
// counters and not its output's backpressure. A loaded host (RAVEN's
// parallel suite on 4 vCPUs) only slows progress, so it never trips this;
// a wait that can no longer end fails here with a message instead of
// running into ctest's timeout.
constexpr Duration no_progress_limit = Duration::seconds(20);

// The server's observable progress, compared between polls.
struct Progress final {
    stxlib::mcp::ServerCounters counters{};
    bool backed_up{false};

    static Progress of(const Server& server) {
        const Progress result{server.counters(), server.output_backed_up()};
        return result;
    }

    bool same(const Progress& other) const {
        const stxlib::mcp::ServerCounters& a = counters;
        const stxlib::mcp::ServerCounters& b = other.counters;
        const bool result = a.messages_read == b.messages_read && a.replies_sent == b.replies_sent &&
                            a.notifications_sent == b.notifications_sent && a.input_holds == b.input_holds &&
                            a.edge_drains == b.edge_drains && a.replies_discarded == b.replies_discarded &&
                            backed_up == other.backed_up;
        return result;
    }
};

// Polls until `done` holds; false, with a message, after no_progress_limit
// without progress. The first time it has to wait it says on what.
template <typename Done>
bool wait_with_progress(const Server& server, const Done& done, const char* const what) {
    bool told = false;
    Progress last = Progress::of(server);
    IntervalTime moved = IntervalTime::now();
    while (!done()) {
        if (!told) {
            std::fprintf(stderr, "mcp_tests: waiting for %s\n", what);
            told = true;
        }
        stxlib::sleep_for(Duration::milliseconds(1));
        const Progress now = Progress::of(server);
        if (!now.same(last)) {
            last = now;
            moved = IntervalTime::now();
        } else if (!(IntervalTime::now() < moved.after(no_progress_limit))) {
            std::fprintf(stderr, "mcp_tests: no progress for 20 s while waiting for %s\n", what);
            ::stxlib_tests::check(false, "a wait made no progress", __FILE__, __LINE__);
            return false;
        }
    }
    return true;
}

bool wait_for_counters(const Server& server, bool (*done)(const stxlib::mcp::ServerCounters&), const char* const what) {
    const bool result = wait_with_progress(server, [&] { return done(server.counters()); }, what);
    return result;
}

bool input_pushed_back(const stxlib::mcp::ServerCounters& counters) { return counters.input_holds >= 1; }

// Waits until the server's output waits on the client, as wait_for_counters
// waits.
bool wait_for_backed_up(const Server& server, const char* const what) {
    const bool result = wait_with_progress(server, [&] { return server.output_backed_up(); }, what);
    return result;
}

// Waits until the output is full for good, not passing: the server has
// pushed back on its input with its output backed up, and then reads no
// further message while the flooder still has requests to write. A pending
// send alone can be the edge's writer behind under load with room left in
// the pipe (the 120 s timeouts under RAVEN's parallel suite: after stop()
// nothing more was produced, the writer caught up, and "stays backed up"
// never came). Reading stops for good only when the pipe, the edge and the
// lanes are all full, since the flooder keeps the input supplied; one
// unchanged read count across settle_polls polls with the output backed up
// at each, while the flooder is still writing, is that state.
bool wait_for_full_output(const Server& server, const Flood& flood, const char* const what) {
    constexpr int settle_polls = 200;
    stxlib::u64 read = server.counters().messages_read;
    int still = 0;
    const bool result = wait_with_progress(
        server,
        [&] {
            const stxlib::mcp::ServerCounters counters = server.counters();
            const bool holding = counters.input_holds >= 1 && server.output_backed_up() &&
                                 flood.sent.load() < flood_requests && !flood.failed.load();
            if (!holding || counters.messages_read != read) {
                read = counters.messages_read;
                still = 0;
                return false;
            }
            still = still + 1;
            return still >= settle_polls;
        },
        what);
    return result;
}

void client_stops_reading() {
    Fixture fixture;
    Client client;
    if (!open_client(client, fixture, 16 * 1024)) return;
    Flood flood;
    flood.client = &client;
    OperationResult<stxlib::Thread> started = stxlib::Thread::start(&flood_entry, &flood);
    CHECK(started.succeeded());
    if (started.failed()) return;
    stxlib::Thread flooder = static_cast<OperationResult<stxlib::Thread>&&>(started).take_value();
    // Nobody reads the output. The server answers until the output's pipe,
    // the edge and the lanes are full, then pushes back on its input: it
    // says so (input_holds), with a message it has not read in the window,
    // so what it has read is short of what was sent. The output backed up
    // first: an input hold alone can be passing (a pump behind under load,
    // with room still in the pipe), and a stop then would leave nothing
    // queued to back up (the probe of 2026-12-06: 62 KB written, all of it
    // in the pipe).
    if (!wait_for_full_output(client.server, flood, "the server's output to fill and its input to stop")) {
        client.server.abort();
        static_cast<void>(client.server.wait());
        static_cast<void>(flooder.join());
        return;
    }
    const stxlib::u64 last = client.server.counters().messages_read;
    CHECK(last > 0);
    CHECK(last < static_cast<stxlib::u64>(flood_requests));
    // The server stays responsive: notifications and queries return at once
    // (a full notice channel drops its oldest).
    const IntervalTime before = IntervalTime::now();
    for (int index = 0; index < 200; ++index) client.server.notify_tools_changed();
    static_cast<void>(client.server.counters());
    static_cast<void>(client.server.client());
    CHECK(IntervalTime::now() < before.after(Duration::seconds(2)));
    // stop() ends serving; the flush waits on the client, which shows as
    // backpressure. abort() (the program's escalation) discards, and the
    // edge's blocked write and read are cancelled and joined.
    client.server.stop();
    CHECK(wait_for_backed_up(client.server, "the server's output to stay backed up"));
    client.server.abort();
    CHECK(client.server.wait() == ServeEnd::stopped);
    // The server's input is closed: the flooder's write fails and it ends.
    CHECK(flooder.join() == stxlib::JoinResult::joined);
    CHECK(flood.failed.load() || flood.sent.load() == flood_requests);
    CHECK(fixture.input_ended.load() == 0);
}

// ---- a server on streams of a loop the program owns ----------------------------------------------

struct LoopClient final {
    std::string pending{};
    std::atomic<int> lines{0};
    std::atomic<bool> ended{false};
    stxlib::Mutex mutex{};
};

stxlib::io::Take loop_client_message(void* const context, const stxlib::io::Message& message) noexcept {
    LoopClient& client = *static_cast<LoopClient*>(context);
    {
        stxlib::ScopedLock lock(client.mutex);
        client.pending.append(reinterpret_cast<const char*>(message.bytes.data()), message.bytes.count());
        client.pending.push_back('\n');
    }
    client.lines.fetch_add(1);
    return stxlib::io::Take::taken;
}

void loop_client_ended(void* const context, const stxlib::io::StreamId stream,
                       const stxlib::io::StreamEnd& end) noexcept {
    static_cast<void>(stream);
    static_cast<void>(end);
    (*static_cast<LoopClient*>(context)).ended.store(true);
}

bool wait_lines(const LoopClient& client, const int count) {
    for (int round = 0; round < 5000; ++round) {
        if (client.lines.load() >= count) return true;
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    return false;
}

void server_on_own_loop() {
    Fixture fixture;
    ServerIdentity identity;
    identity.name = "app.example.loop";
    identity.version = "1";
    ServerOptions options;
    options.message_limit = 16 * 1024;
    OperationResult<Server> created = Server::create(identity, options, ServerEvents{&fixture, nullptr, &on_input_ended,
                                                                                     nullptr, nullptr});
    CHECK(created.succeeded());
    if (created.failed()) return;
    Server server = static_cast<OperationResult<Server>&&>(created).take_value();
    bind_everything(server, fixture);
    stxlib::io::LoopLimits limits;
    limits.receive_window_bytes = stxlib::mcp::stream_window_bytes(options);
    // The client's events context outlives the loop thread (~LoopThread
    // raises the ended events of the streams still open).
    LoopClient client;
    OperationResult<stxlib::io::LoopThread> made = stxlib::io::LoopThread::start(limits, stxlib::io::UiWake{});
    CHECK(made.succeeded());
    if (made.failed()) return;
    stxlib::io::LoopThread thread = static_cast<OperationResult<stxlib::io::LoopThread>&&>(made).take_value();
    stxlib::io::Loop& loop = thread.loop();
    const stxlib::io::StreamEvents client_events{&client, &loop_client_message, nullptr, &loop_client_ended, nullptr};
    OperationResult<stxlib::io::StreamPair> pair = loop.open_pair(stxlib::mcp::stream_options(options),
                                                                  server.stream_events(), stxlib::io::StreamOptions{},
                                                                  client_events);
    CHECK(pair.succeeded());
    if (pair.failed()) return;
    const stxlib::io::StreamId served = (*pair.value()).first;
    const stxlib::io::StreamId peer = (*pair.value()).second;
    // A request sent before start waits in the window.
    const std::string early = modern("1", "server/discover", "") + "\n";
    CHECK(loop.send(peer, View<Byte>(reinterpret_cast<const Byte*>(early.data()), early.size())) ==
          stxlib::io::SendResult::accepted);
    stxlib::sleep_for(Duration::milliseconds(20));
    CHECK(client.lines.load() == 0);
    CHECK(server.start(loop, served, served).succeeded());
    CHECK(wait_lines(client, 1));
    // An over-long line is answered -32600 and the stream goes on.
    const std::string huge = std::string(20 * 1024, 'x') + "\n" + modern("2", "server/discover", "") + "\n";
    CHECK(loop.send(peer, View<Byte>(reinterpret_cast<const Byte*>(huge.data()), huge.size())) ==
          stxlib::io::SendResult::accepted);
    CHECK(wait_lines(client, 3));
    {
        stxlib::ScopedLock lock(client.mutex);
        CHECK(contains(client.pending, "-32600"));
        CHECK(contains(client.pending, R"("id":2)"));
    }
    CHECK(server.counters().oversized_messages == 1);
    // The client ends its sending: serving ends as input_ended, and the
    // connection is closed after what was queued.
    CHECK(loop.close(peer, stxlib::io::CloseMode::flush) == stxlib::io::CloseResult::accepted);
    CHECK(server.wait() == ServeEnd::input_ended);
    CHECK(fixture.input_ended.load() == 1);
    // The server's stream is gone; the loop stops after the server.
    stxlib::io::Stopping stopping = thread.stop();
    CHECK(stopping.join() == stxlib::JoinResult::joined);
}

// ---- stop(): a flush while the client reads, abort() when it does not ----------------------------

// A loop client that holds its messages back (pushback) while `holding`.
struct HeldClient final {
    std::atomic<bool> holding{true};
    std::atomic<int> lines{0};
};

stxlib::io::Take held_client_message(void* const context, const stxlib::io::Message& message) noexcept {
    static_cast<void>(message);
    HeldClient& client = *static_cast<HeldClient*>(context);
    if (client.holding.load()) return stxlib::io::Take::would_block;
    client.lines.fetch_add(1);
    return stxlib::io::Take::taken;
}

struct WaitCall final {
    Server* server{nullptr};
    std::atomic<bool> returned{false};
    ServeEnd end{ServeEnd::stopped};
};

void wait_entry(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    WaitCall& call = *static_cast<WaitCall*>(context);
    call.end = (*call.server).wait();
    call.returned.store(true);
}

// A server on a loop pair whose client holds its input: requests are sent
// until the server pushes back, so replies are queued behind a client that
// is not reading. Then stop(), and `reads` decides: the client reads again
// (every queued reply arrives) or never does (abort() ends the wait).
void stop_with_queued_replies(const bool reads) {
    Fixture fixture;
    ServerIdentity identity;
    identity.name = "app.example.stop";
    identity.version = "1";
    ServerOptions options;
    options.message_limit = 16 * 1024;
    OperationResult<Server> created = Server::create(identity, options, ServerEvents{});
    CHECK(created.succeeded());
    if (created.failed()) return;
    Server server = static_cast<OperationResult<Server>&&>(created).take_value();
    bind_everything(server, fixture);
    stxlib::io::LoopLimits limits;
    limits.receive_window_bytes = stxlib::mcp::stream_window_bytes(options);
    // The client's events context outlives the loop thread (~LoopThread
    // raises the ended events of the streams still open).
    HeldClient client;
    OperationResult<stxlib::io::LoopThread> made = stxlib::io::LoopThread::start(limits, stxlib::io::UiWake{});
    CHECK(made.succeeded());
    if (made.failed()) return;
    stxlib::io::LoopThread thread = static_cast<OperationResult<stxlib::io::LoopThread>&&>(made).take_value();
    stxlib::io::Loop& loop = thread.loop();
    const stxlib::io::StreamEvents client_events{&client, &held_client_message, nullptr, nullptr, nullptr};
    OperationResult<stxlib::io::StreamPair> pair = loop.open_pair(stxlib::mcp::stream_options(options),
                                                                  server.stream_events(), stxlib::io::StreamOptions{},
                                                                  client_events);
    CHECK(pair.succeeded());
    if (pair.failed()) return;
    const stxlib::io::StreamId served = (*pair.value()).first;
    const stxlib::io::StreamId peer = (*pair.value()).second;
    CHECK(server.start(loop, served, served).succeeded());
    // Requests until the server says it stops reading them with its output
    // full (the client holds the replies): both, since an input hold alone
    // can be passing under load (client_stops_reading).
    for (int index = 0; index < 20000 && !(input_pushed_back(server.counters()) && server.output_backed_up());
         ++index) {
        const std::string framed = modern(std::to_string(100 + index), "server/discover", "") + "\n";
        const stxlib::io::SendResult sent =
            loop.send(peer, View<Byte>(reinterpret_cast<const Byte*>(framed.data()), framed.size()));
        // The send's pace while the window is full, not a settle window.
        if (sent != stxlib::io::SendResult::accepted) stxlib::sleep_for(Duration::milliseconds(2));
    }
    CHECK(input_pushed_back(server.counters()));
    CHECK(server.output_backed_up());
    CHECK(server.counters().messages_read > 0);
    server.stop();
    wait_for_backed_up(server, "the server's output to back up");
    WaitCall call;
    call.server = &server;
    OperationResult<stxlib::Thread> started = stxlib::Thread::start(&wait_entry, &call);
    CHECK(started.succeeded());
    if (started.failed()) return;
    stxlib::Thread waiter = static_cast<OperationResult<stxlib::Thread>&&>(started).take_value();
    // stop() alone does not discard: the flush waits on the client.
    stxlib::sleep_for(Duration::milliseconds(50));
    CHECK(!call.returned.load());
    if (reads) {
        client.holding.store(false);
        loop.resume(peer);
    } else {
        server.abort();
    }
    CHECK(waiter.join() == stxlib::JoinResult::joined);
    CHECK(call.end == ServeEnd::stopped);
    const stxlib::u64 read = server.counters().messages_read;
    if (reads) {
        // Every request read was answered, and every answer arrived.
        for (int round = 0; round < 2000 && static_cast<stxlib::u64>(client.lines.load()) < read; ++round) {
            stxlib::sleep_for(Duration::milliseconds(1));
        }
        CHECK(static_cast<stxlib::u64>(client.lines.load()) == read);
        CHECK(server.counters().replies_discarded == 0);
    } else {
        CHECK(static_cast<stxlib::u64>(client.lines.load()) < read);
    }
    static_cast<void>(loop.close(peer, stxlib::io::CloseMode::discard));
    stxlib::io::Stopping stopping = thread.stop();
    CHECK(stopping.join() == stxlib::JoinResult::joined);
}

void stop_flushes_to_a_reader() { stop_with_queued_replies(true); }

void abort_ends_a_stalled_flush() { stop_with_queued_replies(false); }

// ---- abort() during the own edge's final drain -------------------------------------------------

bool one_reply_sent(const stxlib::mcp::ServerCounters& counters) { return counters.replies_sent >= 1; }

bool drain_begun(const stxlib::mcp::ServerCounters& counters) { return counters.edge_drains >= 1; }

// The reply's size, from the limits the path is built with, so the drain
// always starts with its writer blocked:
// - above the largest pipe buffer of any host (64 KiB: Linux's default 16
//   pages, macOS's big pipe, the 65536 stxlib's Windows pipes ask for), so
//   the writer cannot finish while nobody reads;
// - small enough that what the pipe does not take fits the edge before
//   the server's output stream ends: the server's own lanes (8 x 32 KiB)
//   and the stream window (message_limit plus slack) hold the whole reply,
//   and the edge's writer queue (32 deliveries) holds what is past the
//   pipe even when the pipe takes only 16 KiB (macOS's smallest) and each
//   delivery is one 8 KiB socket buffer (macOS's AF_UNIX default, the
//   smallest of the hosts): (96 - 16) / 8 = 10 deliveries, under 32.
// The echo writes the text twice (structured and as a text item).
constexpr usize drain_text_bytes = 48 * 1024;
constexpr usize drain_reply_floor = 2 * drain_text_bytes;
constexpr usize largest_pipe_buffer = 64 * 1024;
constexpr usize smallest_pipe_buffer = 16 * 1024;
constexpr usize smallest_socket_buffer = 8 * 1024;
constexpr usize edge_queue_entries = 32;
constexpr usize drain_message_limit = 1024 * 1024;
static_assert(drain_reply_floor > largest_pipe_buffer, "the pipe cannot take the whole reply");
static_assert((drain_reply_floor + 4096 - smallest_pipe_buffer) / smallest_socket_buffer + 2 < edge_queue_entries,
              "what the pipe does not take fits the edge's writer queue");
static_assert(drain_reply_floor + 4096 < 8 * 32 * 1024 && drain_reply_floor + 4096 < drain_message_limit,
              "the reply fits the server's lanes, its message limit and the stream window");

// start(PipeReader, PipeWriter): one reply larger than any pipe buffer is
// published, then the client ends its input and never reads. wait()
// flushes the output stream into the edge, then drains the edge, whose
// writer is blocked on the full pipe. abort() from this thread interrupts
// the drain: wait() returns, and no event comes after.
void abort_interrupts_the_final_drain() {
    Fixture fixture;
    Client client;
    if (!open_client(client, fixture, drain_message_limit)) return;
    const std::string text(drain_text_bytes, 'x');
    send_line(client, modern("1", "tools/call", R"("name":"echo","arguments":{"text":")" + text + R"("})"));
    // The reply is published whole before the input ends, so the end
    // cannot cancel the call.
    wait_for_counters(client.server, &one_reply_sent, "the large reply to be published");
    client.to_server.close();
    WaitCall call;
    call.server = &client.server;
    OperationResult<stxlib::Thread> started = stxlib::Thread::start(&wait_entry, &call);
    CHECK(started.succeeded());
    if (started.failed()) return;
    stxlib::Thread waiter = static_cast<OperationResult<stxlib::Thread>&&>(started).take_value();
    // The drain has begun, and cannot end by itself: nobody reads the pipe.
    wait_for_counters(client.server, &drain_begun, "wait() to begin draining the edge");
    CHECK(!call.returned.load());
    client.server.abort();
    CHECK(waiter.join() == stxlib::JoinResult::joined);
    CHECK(call.returned.load());
    CHECK(call.end == ServeEnd::input_ended);
    CHECK(client.server.counters().edge_drains == 1);
    CHECK(fixture.input_ended.load() == 1);
    CHECK(fixture.started.load() == fixture.finished.load());
    // Nothing calls back after wait() returned, through the server's end.
    const int seen = fixture.client_seen.load();
    const int ended = fixture.input_ended.load();
    const int finished = fixture.finished.load();
    client.server = Server();
    CHECK(fixture.client_seen.load() == seen && fixture.input_ended.load() == ended &&
          fixture.finished.load() == finished);
    // The edge closed the pipe: the client reads what was written, then
    // the end, and never the whole reply. What arrived is at most what the
    // pipe held (Linux's 64 KiB takes more than the text once, so the bound
    // is the reply, not the text), and the reply's line never ends: its
    // newline, the last byte written, never came.
    usize total = 0;
    bool line_ended = false;
    for (;;) {
        Byte buffer[4096];
        OperationResult<PipeRead> got = client.from_server.read(MutableView<Byte>(buffer));
        if (got.failed() || (*got.value()).is_end()) break;
        const usize count = *(*got.value()).byte_count();
        for (usize index = 0; index < count; ++index) {
            if (buffer[index] == static_cast<Byte>('\n')) line_ended = true;
        }
        total += count;
    }
    CHECK(total <= largest_pipe_buffer && total < drain_reply_floor);
    CHECK(!line_ended);
}

// ---- creation, binding and starting refusals -------------------------------------------------------

void refusals() {
    ServerIdentity nameless;
    CHECK(Server::create(nameless, ServerOptions{}, ServerEvents{}).failed());
    ServerIdentity identity;
    identity.name = "app.example.refusals";
    ServerOptions too_many;
    too_many.handler_tasks = stxlib::task_group_capacity;
    CHECK(Server::create(identity, too_many, ServerEvents{}).failed());
    ServerOptions tiny;
    tiny.message_limit = 10;
    CHECK(Server::create(identity, tiny, ServerEvents{}).failed());

    OperationResult<Server> created = Server::create(identity, ServerOptions{}, ServerEvents{});
    CHECK(created.succeeded());
    if (created.failed()) return;
    Server server = static_cast<OperationResult<Server>&&>(created).take_value();
    CHECK(!server.started());
    CHECK(server.wait() == ServeEnd::stopped); // never started
    Fixture fixture;

    ToolSpec spec;
    spec.name = "has space";
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::invalid_argument);
    spec.name = "";
    CHECK(server.bind_tool(spec, &echo_tool, &fixture).failed());
    spec.name = "ok";
    spec.input_schema = R"({"type":"object","properties":{"a":{"$ref":"#/x"}}})";
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::unsupported);
    spec.input_schema = R"({"type":"object","anyOf":[]})";
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::unsupported);
    spec.input_schema = R"({"type":"string"})";
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::invalid_argument);
    spec.input_schema = R"({"type":"object",)";
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::invalid_argument);
    spec.input_schema = R"({"$schema":"http://json-schema.org/draft-04/schema#","type":"object"})";
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::unsupported);
    spec.input_schema = TextView();
    spec.output_schema = R"({"type":"array"})";
    CHECK(server.bind_tool(spec, &echo_tool, &fixture).failed());
    spec.output_schema = TextView();
    CHECK(server.bind_tool(spec, &echo_tool, &fixture).succeeded());
    CHECK(kind_of(server.bind_tool(spec, &echo_tool, &fixture)) == ErrorKind::already_exists);
    CHECK(kind_of(server.unbind_tool("absent")) == ErrorKind::not_found);
    CHECK(server.unbind_tool("ok").succeeded());

    ResourceTemplateSpec bad_template;
    bad_template.uri_template = "gui://{a{b}}";
    CHECK(server.bind_resource_template(bad_template, &outline_resource, &fixture).failed());
    bad_template.uri_template = "gui://{}";
    CHECK(server.bind_resource_template(bad_template, &outline_resource, &fixture).failed());
    bad_template.uri_template = "gui://{open";
    CHECK(server.bind_resource_template(bad_template, &outline_resource, &fixture).failed());
    bad_template.uri_template = "gui://{+reserved}";
    CHECK(server.bind_resource_template(bad_template, &outline_resource, &fixture).failed());
    CHECK(server.unbind_resource("gui://nothing").failed());
    CHECK(server.unbind_prompt("nothing").failed());

    // Starting twice is refused; closed ends are refused.
    CHECK(server.start(stxlib::PipeReader(), stxlib::PipeWriter()).failed());
    OperationResult<PipePair> first = stxlib::create_pipe();
    OperationResult<PipePair> second = stxlib::create_pipe();
    CHECK(first.succeeded() && second.succeeded());
    if (first.failed() || second.failed()) return;
    PipePair in = static_cast<OperationResult<PipePair>&&>(first).take_value();
    PipePair out = static_cast<OperationResult<PipePair>&&>(second).take_value();
    CHECK(server.start(static_cast<stxlib::PipeReader&&>(in.reader), static_cast<stxlib::PipeWriter&&>(out.writer))
              .succeeded());
    OperationResult<PipePair> third = stxlib::create_pipe();
    OperationResult<PipePair> fourth = stxlib::create_pipe();
    if (third.succeeded() && fourth.succeeded()) {
        PipePair again_in = static_cast<OperationResult<PipePair>&&>(third).take_value();
        PipePair again_out = static_cast<OperationResult<PipePair>&&>(fourth).take_value();
        const OperationStatus again = server.start(static_cast<stxlib::PipeReader&&>(again_in.reader),
                                                   static_cast<stxlib::PipeWriter&&>(again_out.writer));
        CHECK(again.failed() && (*again.error()).kind() == ErrorKind::invalid_argument);
    }
    in.writer.close();
    CHECK(server.wait() == ServeEnd::input_ended);
}

void client_identity() {
    // 131 bytes; byte 128 is inside the first é, so the cut backs off to 127.
    const std::string long_name = std::string(127, 'n') + "\xC3\xA9\xC3\xA9";
    const ClientIdentity cut = ClientIdentity::of(view_of(long_name), "1", "", "");
    CHECK(cut.name().count() == 127);
    CHECK(text_of(cut.name()) == std::string(127, 'n'));
    const ClientIdentity same = ClientIdentity::of(view_of(long_name), "1", "", "");
    CHECK(cut == same);
    CHECK(cut != ClientIdentity::of("other", "1", "", ""));
    CHECK(ClientIdentity().empty());
    CHECK(stxlib::mcp::legacy_protocol_version_count == 3);
    CHECK(text_of(stxlib::mcp::legacy_protocol_version(0)) == "2025-11-25");
}

// ---- the schema subset ------------------------------------------------------------------------------

std::string validation_problem(const TextView schema_text, const std::string& value) {
    OperationResult<stxlib::mcp::detail::Schema> compiled = stxlib::mcp::detail::Schema::compile(schema_text);
    CHECK(compiled.succeeded());
    if (compiled.failed()) return "<schema refused>";
    const stxlib::mcp::detail::Schema& schema = *compiled.value();
    OperationResult<JsonDocument> parsed = JsonDocument::parse(view_of(value));
    CHECK(parsed.succeeded());
    if (parsed.failed()) return "<value refused>";
    const JsonDocument& document = *parsed.value();
    Utf8String problem;
    const OperationStatus checked = schema.validate(document, document.root(), problem);
    if (checked.succeeded()) return "";
    return text_of(problem.view());
}

void schema_subset() {
    constexpr TextView shape = R"({"type":"object","properties":{)"
                              R"("count":{"type":"integer","minimum":1,"maximum":10},)"
                              R"("ratio":{"type":"number","exclusiveMinimum":0,"exclusiveMaximum":1},)"
                              R"("name":{"type":"string","minLength":2,"maxLength":3},)"
                              R"("mode":{"enum":["fast","slow",1]},)"
                              R"("fixed":{"const":true},)"
                              R"("list":{"type":"array","items":{"type":"integer"},"minItems":1,"maxItems":3},)"
                              R"("any":{"type":["string","null"]},)"
                              R"("never":false,)"
                              R"("a/b":{"type":"object","additionalProperties":{"type":"boolean"},"maxProperties":1})"
                              R"(},"required":["count"],"additionalProperties":false})";
    CHECK(validation_problem(shape, R"({"count":5})").empty());
    CHECK(validation_problem(shape, R"({"count":5.0})").empty()); // 5.0 is an integer
    CHECK(contains(validation_problem(shape, R"({})"), "missing the required member count"));
    CHECK(validation_problem(shape, R"({"count":0})") == "/count: below the minimum");
    CHECK(validation_problem(shape, R"({"count":11})") == "/count: above the maximum");
    CHECK(validation_problem(shape, R"({"count":1.5})") == "/count: expected integer, got number");
    CHECK(contains(validation_problem(shape, R"({"count":1,"ratio":1})"), "/ratio"));
    CHECK(validation_problem(shape, R"({"count":1,"ratio":0.5})").empty());
    CHECK(contains(validation_problem(shape, R"({"count":1,"name":"a"})"), "minimum length"));
    CHECK(validation_problem(shape, R"({"count":1,"name":"ééé"})").empty()); // three scalars, six bytes
    CHECK(contains(validation_problem(shape, R"({"count":1,"name":"abcd"})"), "maximum length"));
    CHECK(validation_problem(shape, R"({"count":1,"mode":"slow"})").empty());
    CHECK(validation_problem(shape, R"({"count":1,"mode":1.0})").empty());
    CHECK(contains(validation_problem(shape, R"({"count":1,"mode":"other"})"), "allowed values"));
    CHECK(contains(validation_problem(shape, R"({"count":1,"fixed":false})"), "required value"));
    CHECK(validation_problem(shape, R"({"count":1,"list":[1,"two"]})") == "/list/1: expected integer, got string");
    CHECK(contains(validation_problem(shape, R"({"count":1,"list":[]})"), "fewer items"));
    CHECK(contains(validation_problem(shape, R"({"count":1,"list":[1,2,3,4]})"), "more items"));
    CHECK(validation_problem(shape, R"({"count":1,"any":null})").empty());
    CHECK(contains(validation_problem(shape, R"({"count":1,"any":3})"), "one of the declared types"));
    CHECK(contains(validation_problem(shape, R"({"count":1,"never":1})"), "/never: no value"));
    CHECK(contains(validation_problem(shape, R"({"count":1,"other":1})"), "/other: no value"));
    CHECK(contains(validation_problem(shape, R"({"count":1,"a/b":{"x":1}})"), "/a~1b/x: expected boolean"));
    CHECK(contains(validation_problem(shape, R"({"count":1,"a/b":{"x":true,"y":true}})"), "more members"));
    CHECK(validation_problem(shape, R"([1])") == "(the arguments): expected object, got array");

    // Depth: 32 levels compile, 33 do not.
    std::string deep;
    for (int level = 0; level < 33; ++level) deep += R"({"type":"object","properties":{"x":)";
    deep += "true";
    for (int level = 0; level < 33; ++level) deep += "}}";
    OperationResult<stxlib::mcp::detail::Schema> too_deep = stxlib::mcp::detail::Schema::compile(view_of(deep));
    CHECK(too_deep.failed() && (*too_deep.error()).kind() == ErrorKind::limit_exceeded);

    OperationResult<stxlib::mcp::detail::Schema> draft7 = stxlib::mcp::detail::Schema::compile(
        R"({"$schema":"http://json-schema.org/draft-07/schema#","type":"object","title":"t","x-extension":1})");
    CHECK(draft7.succeeded());
    OperationResult<stxlib::mcp::detail::Schema> tuple =
        stxlib::mcp::detail::Schema::compile(R"({"type":"array","items":[{"type":"string"}]})");
    CHECK(tuple.failed());
    OperationResult<stxlib::mcp::detail::Schema> bad_type = stxlib::mcp::detail::Schema::compile(R"({"type":"text"})");
    CHECK(bad_type.failed());
    OperationResult<stxlib::mcp::detail::Schema> pattern =
        stxlib::mcp::detail::Schema::compile(R"({"type":"string","pattern":"^a"})");
    CHECK(pattern.failed() && (*pattern.error()).kind() == ErrorKind::unsupported);
    CHECK(contains(text_of((*pattern.error()).message()), "pattern"));
}


// ---- skills (SEP-2640) ------------------------------------------------------------------------

View<Byte> bytes_of(const std::string& text) {
    const View<Byte> result(reinterpret_cast<const Byte*>(text.data()), text.size());
    return result;
}

std::string sha256_text(const std::string& bytes) {
    constexpr char digits[] = "0123456789abcdef";
    const stxlib::hash::Digest digest = stxlib::hash::sha256(bytes_of(bytes));
    std::string result = "sha256:";
    for (const Byte value : digest.bytes) {
        result.push_back(digits[value >> 4]);
        result.push_back(digits[value & 15U]);
    }
    return result;
}

// Standard base64 with padding (RFC 4648 section 4), as blobs are sent.
std::string from_base64(const std::string& text) {
    const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result{};
    unsigned buffer = 0;
    int bits = 0;
    for (const char character : text) {
        if (character == '=') break;
        const usize value = alphabet.find(character);
        CHECK(value != std::string::npos);
        if (value == std::string::npos) return result;
        buffer = (buffer << 6U) | static_cast<unsigned>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            result.push_back(static_cast<char>((buffer >> static_cast<unsigned>(bits)) & 0xFFU));
        }
    }
    return result;
}

const std::string refunds_body = "# Refunds\n\nRead references/POLICY.md, then pick a template from templates/.\n";
const std::string policy_text = "Refund within 30 days.\n";
const std::string email_text = "Dear customer,\n";
const std::string eu_text = "Sehr geehrte Kundin, \xC3\xBC\n";
const std::string script_bytes = std::string("\x00\xFF\x10\x80", 4);

void bind_skills(Server& server) {
    static const SkillMetadata metadata[] = {{"version", "2.1.0"}, {"owner", "billing \"team\""}};
    // Given out of order: the manifest lists them by path after SKILL.md.
    const SkillFile files[] = {
        {"templates/email.md", bytes_of(email_text), ""},
        {"references/POLICY.md", bytes_of(policy_text), ""},
        {"templates/regional/eu.md", bytes_of(eu_text), ""},
        {"scripts/check.bin", bytes_of(script_bytes), ""},
    };
    SkillSpec refunds;
    refunds.path = "acme/billing/refunds";
    refunds.frontmatter.name = "refunds";
    refunds.frontmatter.description = "Process refund requests per policy";
    refunds.frontmatter.metadata = View<SkillMetadata>(metadata);
    refunds.body = view_of(refunds_body);
    refunds.files = View<SkillFile>(files);
    CHECK(server.bind_skill(refunds).succeeded());
    SkillSpec git;
    git.path = "git-workflow";
    git.frontmatter.name = "git-workflow";
    git.frontmatter.description = "Branch and commit conventions";
    git.body = "Use short branches.\n";
    CHECK(server.bind_skill(git).succeeded());
    SkillSpec triage;
    triage.path = "acme/support/triage";
    triage.frontmatter.name = "triage";
    triage.frontmatter.description = "Sort support tickets";
    CHECK(server.bind_skill(triage).succeeded());
}

// The bytes of a resources/read result's one item, text or blob.
std::string read_bytes(Client& client, const std::string& id, const std::string& uri) {
    const JsonDocument read = exchange_line(client, modern(id, "resources/read", R"("uri":")" + uri + "\""));
    CHECK(count_at(read, "result|contents") == 1);
    CHECK(text_at(read, "result|contents|0|uri") == uri);
    if (has(read, "result|contents|0|text")) return text_at(read, "result|contents|0|text");
    return from_base64(text_at(read, "result|contents|0|blob"));
}

void skill_listing(Client& client) {
    const JsonDocument discovered = exchange_line(client, modern("100", "server/discover", ""));
    CHECK(has(discovered, "result|capabilities|extensions|io.modelcontextprotocol/skills"));
    CHECK(boolean_at(discovered, "result|capabilities|extensions|io.modelcontextprotocol/skills|directoryRead"));
    CHECK(has(discovered, "result|capabilities|resources"));

    // Two entries a page (page_entries), by path; the cursor goes on.
    const JsonDocument first = exchange_line(client, modern("101", "skills/list", ""));
    CHECK(text_at(first, "result|resultType") == "complete");
    CHECK(count_at(first, "result|skills") == 2);
    CHECK(text_at(first, "result|skills|0|uri") == "skill://acme/billing/refunds/SKILL.md");
    CHECK(text_at(first, "result|skills|1|uri") == "skill://acme/support/triage/SKILL.md");
    CHECK(has(first, "result|ttlMs"));
    CHECK(text_at(first, "result|cacheScope") == "private");
    CHECK(has(first, "result|nextCursor"));
    const std::string cursor = text_at(first, "result|nextCursor");
    const JsonDocument second =
        exchange_line(client, modern("102", "skills/list", R"("cursor":")" + cursor + "\""));
    CHECK(count_at(second, "result|skills") == 1);
    CHECK(text_at(second, "result|skills|0|uri") == "skill://git-workflow/SKILL.md");
    CHECK(text_at(second, "result|skills|0|frontmatter|name") == "git-workflow");
    CHECK(!has(second, "result|nextCursor"));
    const JsonDocument stray = exchange_line(client, modern("103", "skills/list", R"("cursor":"page-two")"));
    CHECK(integer_at(stray, "error|code") == -32602);

    // The frontmatter as JSON, and the manifest: SKILL.md first, then by path.
    CHECK(text_at(first, "result|skills|0|frontmatter|name") == "refunds");
    CHECK(text_at(first, "result|skills|0|frontmatter|description") == "Process refund requests per policy");
    CHECK(text_at(first, "result|skills|0|frontmatter|metadata|version") == "2.1.0");
    CHECK(text_at(first, "result|skills|0|frontmatter|metadata|owner") == "billing \"team\"");
    CHECK(!has(first, "result|skills|1|frontmatter|metadata"));
    CHECK(count_at(first, "result|skills|0|resources") == 5);
    const char* const expected[] = {"SKILL.md", "references/POLICY.md", "scripts/check.bin", "templates/email.md",
                                    "templates/regional/eu.md"};
    const std::string root = "skill://acme/billing/refunds/";
    for (usize index = 0; index < 5; ++index) {
        const std::string place = "result|skills|0|resources|" + std::to_string(index);
        const std::string uri = text_at(first, place + "|uri");
        CHECK(uri == root + expected[index]);
        // Every file read back is the bytes its digest and size promise.
        const std::string bytes = read_bytes(client, std::to_string(110 + index), uri);
        CHECK(text_at(first, place + "|digest") == sha256_text(bytes));
        CHECK(integer_at(first, place + "|size") == static_cast<i64>(bytes.size()));
        if (index == 1) {
            CHECK(bytes == policy_text);
        }
        if (index == 2) {
            CHECK(bytes == script_bytes); // a blob: not a text type
        }
        if (index == 4) {
            CHECK(bytes == eu_text);
        }
    }
    // SKILL.md: the frontmatter the server wrote (double-quoted scalars, so
    // the YAML reads back to the entry's JSON), then the body.
    const std::string skill_file = read_bytes(client, "120", root + "SKILL.md");
    CHECK(skill_file == "---\nname: \"refunds\"\ndescription: \"Process refund requests per policy\"\nmetadata:\n"
                        "  \"version\": \"2.1.0\"\n  \"owner\": \"billing \\\"team\\\"\"\n---\n" +
                            refunds_body);

    // skills/get: the same entry, no cursor; -32602 for anything not a
    // skill's SKILL.md.
    const JsonDocument got =
        exchange_line(client, modern("121", "skills/get", R"("uri":"skill://acme/billing/refunds/SKILL.md")"));
    CHECK(text_at(got, "result|resultType") == "complete");
    CHECK(text_at(got, "result|skill|uri") == "skill://acme/billing/refunds/SKILL.md");
    CHECK(count_at(got, "result|skill|resources") == 5);
    CHECK(text_at(got, "result|skill|resources|0|digest") == text_at(first, "result|skills|0|resources|0|digest"));
    CHECK(text_at(got, "result|skill|frontmatter|metadata|owner") == "billing \"team\"");
    CHECK(!has(got, "result|nextCursor"));
    const JsonDocument unknown =
        exchange_line(client, modern("122", "skills/get", R"("uri":"skill://acme/billing/other/SKILL.md")"));
    CHECK(integer_at(unknown, "error|code") == -32602);
    CHECK(text_at(unknown, "error|data|uri") == "skill://acme/billing/other/SKILL.md");
    const JsonDocument a_file =
        exchange_line(client, modern("123", "skills/get", R"("uri":"skill://acme/billing/refunds/references/)"
                                                          R"(POLICY.md")"));
    CHECK(integer_at(a_file, "error|code") == -32602);
    const JsonDocument no_uri = exchange_line(client, modern("124", "skills/get", ""));
    CHECK(integer_at(no_uri, "error|code") == -32602);

    // resources/list names each SKILL.md beside the bound resources.
    const JsonDocument resources = exchange_line(client, modern("125", "resources/list", ""));
    CHECK(count_at(resources, "result|resources") == 4);
    CHECK(text_at(resources, "result|resources|1|uri") == "skill://acme/billing/refunds/SKILL.md");
    CHECK(text_at(resources, "result|resources|1|name") == "refunds");
    CHECK(text_at(resources, "result|resources|1|mimeType") == "text/markdown");
}

void skill_directories(Client& client) {
    // A prefix level above the roots: directories only.
    const JsonDocument acme =
        exchange_line(client, modern("130", "resources/directory/read", R"("uri":"skill://acme")"));
    CHECK(count_at(acme, "result|resources") == 2);
    CHECK(text_at(acme, "result|resources|0|uri") == "skill://acme/billing");
    CHECK(text_at(acme, "result|resources|0|name") == "billing");
    CHECK(text_at(acme, "result|resources|0|mimeType") == "inode/directory");
    CHECK(text_at(acme, "result|resources|1|uri") == "skill://acme/support");
    CHECK(has(acme, "result|ttlMs"));
    // A skill root, paged two at a time: SKILL.md (named from the
    // frontmatter), then the subdirectories, by name.
    const std::string root = R"("uri":"skill://acme/billing/refunds")";
    const JsonDocument first = exchange_line(client, modern("131", "resources/directory/read", root));
    CHECK(count_at(first, "result|resources") == 2);
    CHECK(text_at(first, "result|resources|0|uri") == "skill://acme/billing/refunds/SKILL.md");
    CHECK(text_at(first, "result|resources|0|name") == "refunds");
    CHECK(text_at(first, "result|resources|0|mimeType") == "text/markdown");
    CHECK(text_at(first, "result|resources|1|uri") == "skill://acme/billing/refunds/references");
    CHECK(text_at(first, "result|resources|1|mimeType") == "inode/directory");
    CHECK(has(first, "result|nextCursor"));
    const std::string cursor = text_at(first, "result|nextCursor");
    const JsonDocument second =
        exchange_line(client, modern("132", "resources/directory/read", root + R"(,"cursor":")" + cursor + "\""));
    CHECK(count_at(second, "result|resources") == 2);
    CHECK(text_at(second, "result|resources|0|name") == "scripts");
    CHECK(text_at(second, "result|resources|1|name") == "templates");
    CHECK(!has(second, "result|nextCursor"));
    // A subdirectory: a file with its type and size, and a directory below.
    const JsonDocument templates = exchange_line(
        client, modern("133", "resources/directory/read", R"("uri":"skill://acme/billing/refunds/templates")"));
    CHECK(count_at(templates, "result|resources") == 2);
    CHECK(text_at(templates, "result|resources|0|uri") == "skill://acme/billing/refunds/templates/email.md");
    CHECK(text_at(templates, "result|resources|0|name") == "email.md");
    CHECK(text_at(templates, "result|resources|0|mimeType") == "text/markdown");
    CHECK(integer_at(templates, "result|resources|0|size") == static_cast<i64>(email_text.size()));
    CHECK(text_at(templates, "result|resources|1|uri") == "skill://acme/billing/refunds/templates/regional");
    CHECK(text_at(templates, "result|resources|1|mimeType") == "inode/directory");
    // Not directories: a file, nothing, a trailing slash, another scheme.
    const char* const refused[] = {"skill://acme/billing/refunds/templates/email.md", "skill://nothing",
                                   "skill://acme/", "gui://about", "skill://"};
    for (usize index = 0; index < 5; ++index) {
        const std::string params = std::string(R"("uri":")") + refused[index] + "\"";
        const JsonDocument answer =
            exchange_line(client, modern(std::to_string(140 + index), "resources/directory/read", params));
        CHECK(integer_at(answer, "error|code") == -32602);
    }
}

void skill_unbinding(Client& client) {
    CHECK(client.server.unbind_skill("git-workflow").succeeded());
    CHECK(kind_of(client.server.unbind_skill("git-workflow")) == ErrorKind::not_found);
    const JsonDocument gone =
        exchange_line(client, modern("150", "skills/get", R"("uri":"skill://git-workflow/SKILL.md")"));
    CHECK(integer_at(gone, "error|code") == -32602);
    const JsonDocument unread =
        exchange_line(client, modern("151", "resources/read", R"("uri":"skill://git-workflow/SKILL.md")"));
    CHECK(integer_at(unread, "error|code") == -32602);
    const JsonDocument listed = exchange_line(client, modern("152", "skills/list", ""));
    CHECK(count_at(listed, "result|skills") == 2);
    CHECK(!has(listed, "result|nextCursor"));
}

void skills_session() {
    Fixture fixture;
    Client client;
    if (!open_client(client, fixture, 16 * 1024, 2)) return;
    bind_skills(client.server);
    skill_listing(client);
    skill_directories(client);
    skill_unbinding(client);
    client.to_server.close();
    CHECK(client.server.wait() == ServeEnd::input_ended);
}

OperationStatus bind_one(Server& server, const TextView path, const TextView name, const View<SkillFile> files) {
    SkillSpec spec;
    spec.path = path;
    spec.frontmatter.name = name;
    spec.frontmatter.description = "A skill";
    spec.body = "Body.\n";
    spec.files = files;
    const OperationStatus result = server.bind_skill(spec);
    return result;
}

OperationStatus bind_paths(Server& server, const std::vector<std::string>& paths) {
    std::vector<SkillFile> files{};
    for (const std::string& path : paths) files.push_back(SkillFile{view_of(path), bytes_of(email_text), ""});
    const OperationStatus result =
        bind_one(server, "probe/paths", "paths", View<SkillFile>(files.data(), files.size()));
    if (result.succeeded()) CHECK(server.unbind_skill("probe/paths").succeeded());
    return result;
}

void skill_refusals() {
    ServerIdentity identity;
    identity.name = "app.example.skills";
    ServerOptions no_pages;
    no_pages.page_entries = 0;
    CHECK(Server::create(identity, no_pages, ServerEvents{}).failed());
    OperationResult<Server> created = Server::create(identity, ServerOptions{}, ServerEvents{});
    CHECK(created.succeeded());
    if (created.failed()) return;
    Server server = static_cast<OperationResult<Server>&&>(created).take_value();
    const View<SkillFile> none{};

    // The last path segment is the name; names follow the Agent Skills rule.
    CHECK(bind_one(server, "acme/refund", "refunds", none).failed());
    CHECK(kind_of(bind_one(server, "acme/refund", "refunds", none)) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_one(server, "acme/Refunds", "Refunds", none)) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_one(server, "acme/a--b", "a--b", none)) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_one(server, "acme/-a", "-a", none)) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_one(server, "acme//a", "a", none)) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_one(server, "", "a", none)) == ErrorKind::invalid_argument);
    SkillSpec undescribed;
    undescribed.path = "a";
    undescribed.frontmatter.name = "a";
    CHECK(kind_of(server.bind_skill(undescribed)) == ErrorKind::invalid_argument);
    static const SkillMetadata reserved[] = {{"io.modelcontextprotocol/anything", "x"}};
    static const SkillMetadata twice[] = {{"k", "1"}, {"k", "2"}};
    SkillSpec described;
    described.path = "a";
    described.frontmatter.name = "a";
    described.frontmatter.description = "A";
    described.frontmatter.metadata = View<SkillMetadata>(reserved);
    CHECK(kind_of(server.bind_skill(described)) == ErrorKind::invalid_argument);
    described.frontmatter.metadata = View<SkillMetadata>(twice);
    CHECK(kind_of(server.bind_skill(described)) == ErrorKind::invalid_argument);

    // Paths that escape the root, are malformed, repeat, or collide.
    CHECK(bind_paths(server, {"a.md", "b/c.md"}).succeeded());
    const char* const escaping[] = {"../a.md", "b/../../a.md", "/a.md", "./a.md", "b/./a.md", "b/.."};
    for (const char* const path : escaping) {
        CHECK(kind_of(bind_paths(server, {path})) == ErrorKind::invalid_argument);
    }
    const char* const malformed[] = {"", "b//a.md", "b/", "a b.md", "a%20.md", "a\\b.md"};
    for (const char* const path : malformed) {
        CHECK(kind_of(bind_paths(server, {path})) == ErrorKind::invalid_argument);
    }
    CHECK(kind_of(bind_paths(server, {"a.md", "a.md"})) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_paths(server, {"SKILL.md"})) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_paths(server, {"SKILL.md/x"})) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_paths(server, {"b", "b/c.md"})) == ErrorKind::invalid_argument);
    CHECK(kind_of(bind_paths(server, {"b/c.md", "b"})) == ErrorKind::invalid_argument);

    // 512 files with SKILL.md: bound; one more: refused.
    std::vector<std::string> many{};
    for (usize index = 0; index < stxlib::mcp::skill_file_limit - 1; ++index) {
        many.push_back("f" + std::to_string(index) + ".md");
    }
    CHECK(bind_paths(server, many).succeeded());
    many.push_back("one-more.md");
    CHECK(kind_of(bind_paths(server, many)) == ErrorKind::limit_exceeded);

    // 16 MiB in all, SKILL.md included: one file of all of it is refused, as
    // are two that pass it together; one just under it is bound.
    const std::string whole(stxlib::mcp::skill_byte_limit, 'x');
    const std::string half(stxlib::mcp::skill_byte_limit / 2 + 1, 'y');
    const std::string most(stxlib::mcp::skill_byte_limit - 4096, 'z');
    const SkillFile one_whole[] = {{"big.txt", bytes_of(whole), ""}};
    const SkillFile two_halves[] = {{"one.txt", bytes_of(half), ""}, {"two.txt", bytes_of(half), ""}};
    const SkillFile nearly[] = {{"big.txt", bytes_of(most), ""}};
    CHECK(kind_of(bind_one(server, "big", "big", View<SkillFile>(one_whole))) == ErrorKind::limit_exceeded);
    CHECK(kind_of(bind_one(server, "big", "big", View<SkillFile>(two_halves))) == ErrorKind::limit_exceeded);
    CHECK(bind_one(server, "big", "big", View<SkillFile>(nearly)).succeeded());
    CHECK(server.unbind_skill("big").succeeded());

    // Bound twice, or nested inside or around another: already_exists.
    CHECK(bind_one(server, "acme/billing/refunds", "refunds", none).succeeded());
    CHECK(kind_of(bind_one(server, "acme/billing/refunds", "refunds", none)) == ErrorKind::already_exists);
    CHECK(kind_of(bind_one(server, "acme/billing", "billing", none)) == ErrorKind::already_exists);
    CHECK(kind_of(bind_one(server, "acme/billing/refunds/inner", "inner", none)) == ErrorKind::already_exists);
    CHECK(bind_one(server, "acme/billing/refunds-eu", "refunds-eu", none).succeeded());
    CHECK(kind_of(server.unbind_skill("acme/billing")) == ErrorKind::not_found);
}

} // namespace

int main() {
    client_identity();
    schema_subset();
    refusals();
    modern_session();
    legacy_session();
    client_stops_reading();
    stop_flushes_to_a_reader();
    abort_ends_a_stalled_flush();
    abort_interrupts_the_final_drain();
    server_on_own_loop();
    skill_refusals();
    skills_session();
    return stxlib_tests::finish("mcp");
}

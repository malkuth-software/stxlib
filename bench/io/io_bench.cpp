// A benchmark of the I/O layer (include/stxlib/io.hpp; docs/dev/io_layer.md,
// section 14) beside today's path, a PipeReader and a PipeWriter on blocking
// threads (include/stxlib/pipes.hpp), which the MCP server uses now. Not a
// test: it checks nothing and is not registered with ctest.
//
// Measured for each path:
//   - the headline: an MCP-sized request-reply round trip (a 200-byte
//     request, a 1024-byte reply, newline-framed, one in flight) at p50,
//     p99 and p99.9, after a warm-up;
//   - bandwidth: a one-way stream of 8 KiB writes, in MB/s (10^6 bytes);
//   - system calls, wakeups and context switches per message, and CPU time
//     per round trip, over the round trips;
//   - CPU time per MB over the stream;
//   - idle wakeups and context switches per second, with the connections
//     open and quiet.
// Then the residual: what the layer costs beyond today's path (negative
// when it costs less), named on one line.
//
// How each path is shaped:
//   - pipes: two anonymous pipes (one per direction), a server thread
//     blocked in read, the client on the main thread. System calls are
//     counted where the bench makes them: each read and each write_all is
//     one (a message of at most 1 KiB is one write); a wakeup is a read
//     that returns, since each one blocked first.
//   - io_layer: two LoopThreads, a client loop and a server loop, joined by
//     a local endpoint (an AF_UNIX socket on POSIX, a named pipe on
//     Windows). The client's reply event sends the next request and the
//     server's request event sends the reply, so the transport path has no
//     thread of the bench in it. System calls are the loops' own count
//     (LoopProgress::system_calls: reads, writes, probes, accepts) plus
//     their returned waits (LoopProgress::wakes); a wakeup is a returned
//     wait. A send from a loop's own event posts no wake, so none is
//     missed from the count.
// Context switches and CPU time are the whole process's (getrusage on
// POSIX, GetProcessTimes on Windows, which has no per-process switch count:
// "n/a"). The main thread waits for a finish with std::atomic::wait, which
// wakes it once.
//
// The numbers depend on the machine and its load: compare rows of one run,
// or runs made back to back on an idle machine.

#include "stxlib/io.hpp"
#include "stxlib/pipes.hpp"
#include "stxlib/process.hpp"
#include "stxlib/text.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace {

using stxlib::Byte;
using stxlib::i64;
using stxlib::MutableView;
using stxlib::OperationResult;
using stxlib::TextView;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::View;
using stxlib::io::Framing;
using stxlib::io::ListenerId;
using stxlib::io::ListenerOptions;
using stxlib::io::Loop;
using stxlib::io::LoopLimits;
using stxlib::io::LoopProgress;
using stxlib::io::LoopThread;
using stxlib::io::Message;
using stxlib::io::SendResult;
using stxlib::io::Stopping;
using stxlib::io::StreamEvents;
using stxlib::io::Take;
using stxlib::io::StreamId;
using stxlib::io::StreamOptions;
using stxlib::io::UiWake;

constexpr usize request_bytes = 200;
constexpr usize reply_bytes = 1024;
constexpr u32 warm_up = 1000;
constexpr u32 round_trips = 20000;
constexpr usize chunk_bytes = 8 * 1024;
constexpr u64 stream_bytes = static_cast<u64>(256) * 1024 * 1024;
constexpr int idle_milliseconds = 2000;

// ---- Measuring ----

i64 now_ns() {
    const i64 result = static_cast<i64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
    return result;
}

// The process's CPU time and context switches so far; switches is -1 where
// the host does not count them.
struct Usage final {
    i64 cpu_ns{0};
    i64 switches{-1};
};

Usage usage_now() {
    Usage result;
#if defined(_WIN32)
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user) != FALSE) {
        const u64 kernel_units = (static_cast<u64>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
        const u64 user_units = (static_cast<u64>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
        result.cpu_ns = static_cast<i64>((kernel_units + user_units) * 100);
    }
#else
    rusage used{};
    if (::getrusage(RUSAGE_SELF, &used) == 0) {
        const i64 seconds = static_cast<i64>(used.ru_utime.tv_sec) + static_cast<i64>(used.ru_stime.tv_sec);
        const i64 micros = static_cast<i64>(used.ru_utime.tv_usec) + static_cast<i64>(used.ru_stime.tv_usec);
        result.cpu_ns = seconds * 1000000000 + micros * 1000;
        result.switches = static_cast<i64>(used.ru_nvcsw) + static_cast<i64>(used.ru_nivcsw);
    }
#endif
    return result;
}

Usage usage_since(const Usage& before) {
    const Usage after = usage_now();
    Usage result;
    result.cpu_ns = after.cpu_ns - before.cpu_ns;
    result.switches = before.switches < 0 || after.switches < 0 ? -1 : after.switches - before.switches;
    return result;
}

struct Latency final {
    double p50_us{0};
    double p99_us{0};
    double p999_us{0};
};

double rank_us(const std::vector<i64>& sorted, const double fraction) {
    usize index = static_cast<usize>(fraction * static_cast<double>(sorted.size()));
    if (index >= sorted.size()) index = sorted.size() - 1;
    const double result = static_cast<double>(sorted[index]) / 1000.0;
    return result;
}

Latency summarize(std::vector<i64>& samples) {
    Latency result;
    if (samples.empty()) return result;
    std::sort(samples.begin(), samples.end());
    result.p50_us = rank_us(samples, 0.50);
    result.p99_us = rank_us(samples, 0.99);
    result.p999_us = rank_us(samples, 0.999);
    return result;
}

// One path's row.
struct Row final {
    const char* path{""};
    bool complete{false};
    Latency round_trip{};
    double syscalls_per_message{0};
    double wakeups_per_message{0};
    double switches_per_message{-1};
    double cpu_us_per_round_trip{0};
    double megabytes_per_second{0};
    double cpu_ms_per_megabyte{0};
    double idle_wakeups_per_second{0};
    double idle_switches_per_second{-1};
};

double per(const double amount, const double count) {
    const double result = count > 0 ? amount / count : 0;
    return result;
}

double switches_per(const i64 switches, const double count) {
    const double result = switches < 0 ? -1 : per(static_cast<double>(switches), count);
    return result;
}

void fill(Byte* const bytes, const usize count, const char letter) {
    std::memset(bytes, letter, count - 1);
    bytes[count - 1] = static_cast<Byte>('\n');
}

void finish(std::atomic<u32>& done) {
    done.store(1, std::memory_order_release);
    done.notify_one();
}

void wait_for_finish(std::atomic<u32>& done) {
    while (done.load(std::memory_order_acquire) == 0) done.wait(0, std::memory_order_acquire);
}

// ---- Today's path: PipeReader and PipeWriter on blocking threads ----

struct PipeCounts final {
    u64 reads{0};
    u64 writes{0};
};

struct PipeServer final {
    stxlib::PipeReader requests{};
    stxlib::PipeWriter replies{};
    PipeCounts counts{};
    Byte reply[reply_bytes]{};
};

// Answers each newline-ended request with one reply until the client
// closes its end.
void pipe_serve(PipeServer* const server) {
    Byte buffer[4096];
    for (;;) {
        OperationResult<stxlib::PipeRead> read = (*server).requests.read(MutableView<Byte>(buffer, sizeof buffer));
        (*server).counts.reads += 1;
        if (read.failed() || (*read.value()).is_end()) return;
        const usize count = *(*read.value()).byte_count();
        for (usize index = 0; index < count; ++index) {
            if (buffer[index] != static_cast<Byte>('\n')) continue;
            (*server).counts.writes += 1;
            if ((*server).replies.write_all(View<Byte>((*server).reply, reply_bytes)).failed()) return;
        }
    }
}

struct PipeSink final {
    stxlib::PipeReader stream{};
    u64 received{0};
    u64 reads{0};
    i64 finished_ns{0};
};

void pipe_sink(PipeSink* const sink) {
    Byte buffer[64 * 1024];
    for (;;) {
        OperationResult<stxlib::PipeRead> read = (*sink).stream.read(MutableView<Byte>(buffer, sizeof buffer));
        (*sink).reads += 1;
        if (read.failed() || (*read.value()).is_end()) break;
        (*sink).received += *(*read.value()).byte_count();
        if ((*sink).received >= stream_bytes && (*sink).finished_ns == 0) (*sink).finished_ns = now_ns();
    }
}

bool make_pipe(stxlib::PipePair& pair) {
    OperationResult<stxlib::PipePair> made = stxlib::create_pipe();
    if (made.failed()) return false;
    pair = static_cast<OperationResult<stxlib::PipePair>&&>(made).take_value();
    return true;
}

// Reads one newline-ended reply; false when the stream ends or fails.
bool pipe_read_reply(stxlib::PipeReader& reader, PipeCounts& counts) {
    Byte buffer[4096];
    for (;;) {
        OperationResult<stxlib::PipeRead> read = reader.read(MutableView<Byte>(buffer, sizeof buffer));
        counts.reads += 1;
        if (read.failed() || (*read.value()).is_end()) return false;
        const usize count = *(*read.value()).byte_count();
        if (buffer[count - 1] == static_cast<Byte>('\n')) return true;
    }
}

void pipe_round_trips(Row& row) {
    stxlib::PipePair to_server;
    stxlib::PipePair to_client;
    if (!make_pipe(to_server) || !make_pipe(to_client)) return;
    PipeServer server;
    server.requests = static_cast<stxlib::PipeReader&&>(to_server.reader);
    server.replies = static_cast<stxlib::PipeWriter&&>(to_client.writer);
    fill(server.reply, reply_bytes, 'r');
    std::thread serving(&pipe_serve, &server);
    Byte request[request_bytes];
    fill(request, request_bytes, 'q');
    PipeCounts counts;
    std::vector<i64> samples;
    samples.reserve(round_trips);
    bool complete = true;
    // Idle first: the server is blocked in read.
    const Usage idle_before = usage_now();
    std::this_thread::sleep_for(std::chrono::milliseconds(idle_milliseconds));
    const Usage idle = usage_since(idle_before);
    row.idle_wakeups_per_second = 0;
    row.idle_switches_per_second = switches_per(idle.switches, idle_milliseconds / 1000.0);
    Usage before{};
    for (u32 index = 0; complete && index < warm_up + round_trips; ++index) {
        if (index == warm_up) {
            counts = PipeCounts{};
            server.counts = PipeCounts{};
            before = usage_now();
        }
        const i64 started = now_ns();
        counts.writes += 1;
        complete = to_server.writer.write_all(View<Byte>(request, request_bytes)).succeeded() &&
                   pipe_read_reply(to_client.reader, counts);
        if (index >= warm_up) samples.push_back(now_ns() - started);
    }
    const Usage used = usage_since(before);
    to_server.writer.close();
    serving.join();
    if (!complete) return;
    // The server's counts are read after the join.
    const double messages = 2.0 * round_trips;
    const u64 calls = counts.reads + counts.writes + server.counts.reads + server.counts.writes;
    row.round_trip = summarize(samples);
    row.syscalls_per_message = per(static_cast<double>(calls), messages);
    row.wakeups_per_message = per(static_cast<double>(counts.reads + server.counts.reads), messages);
    row.switches_per_message = switches_per(used.switches, messages);
    row.cpu_us_per_round_trip = per(static_cast<double>(used.cpu_ns) / 1000.0, round_trips);
    row.complete = true;
}

void pipe_stream(Row& row) {
    stxlib::PipePair pipe;
    if (!make_pipe(pipe)) return;
    PipeSink sink;
    sink.stream = static_cast<stxlib::PipeReader&&>(pipe.reader);
    std::thread sinking(&pipe_sink, &sink);
    Byte chunk[chunk_bytes];
    std::memset(chunk, 'b', sizeof chunk);
    const Usage before = usage_now();
    const i64 started = now_ns();
    bool complete = true;
    for (u64 sent = 0; complete && sent < stream_bytes; sent += chunk_bytes) {
        complete = pipe.writer.write_all(View<Byte>(chunk, chunk_bytes)).succeeded();
    }
    pipe.writer.close();
    sinking.join();
    const Usage used = usage_since(before);
    if (!complete || sink.finished_ns == 0) {
        row.complete = false;
        return;
    }
    const double megabytes = static_cast<double>(stream_bytes) / 1e6;
    const double seconds = static_cast<double>(sink.finished_ns - started) / 1e9;
    row.megabytes_per_second = per(megabytes, seconds);
    row.cpu_ms_per_megabyte = per(static_cast<double>(used.cpu_ns) / 1e6, megabytes);
}

// ---- The I/O layer: two LoopThreads over a local endpoint ----

// The client's side of the round trips; its events run on the client
// loop's thread.
struct LayerClient final {
    Loop* loop{nullptr};
    std::vector<i64>* samples{nullptr};
    Byte request[request_bytes]{};
    u32 replies{0};
    i64 started{0};
    bool failed{false};
    std::atomic<u32> done{0};
};

void send_request(LayerClient& client, const StreamId stream) {
    client.started = now_ns();
    if ((*client.loop).send(stream, View<Byte>(client.request, request_bytes)) != SendResult::accepted) {
        client.failed = true;
        finish(client.done);
    }
}

Take client_reply(void* const context, const Message& message) noexcept {
    LayerClient& client = *static_cast<LayerClient*>(context);
    const i64 elapsed = now_ns() - client.started;
    if (client.replies >= warm_up) (*client.samples).push_back(elapsed);
    client.replies += 1;
    if (client.replies == warm_up + round_trips) {
        finish(client.done);
        return Take::taken;
    }
    send_request(client, message.grant.stream);
    return Take::taken;
}

// The server's side; its events run on the server loop's thread.
// A refused reply finishes the client's wait, so a failure never leaves the
// main thread waiting.
struct LayerServer final {
    Loop* loop{nullptr};
    std::atomic<u32>* client_done{nullptr};
    Byte reply[reply_bytes]{};
    u64 received{0};
    i64 finished_ns{0};
    std::atomic<bool> failed{false};
    std::atomic<u32> streamed{0};
};

Take server_request(void* const context, const Message& message) noexcept {
    LayerServer& server = *static_cast<LayerServer*>(context);
    if ((*server.loop).send(message.grant.stream, View<Byte>(server.reply, reply_bytes)) != SendResult::accepted) {
        server.failed.store(true, std::memory_order_relaxed);
        finish(*server.client_done);
    }
    return Take::taken;
}

Take server_bytes(void* const context, const Message& message) noexcept {
    LayerServer& server = *static_cast<LayerServer*>(context);
    server.received += message.bytes.count();
    if (server.received >= stream_bytes && server.finished_ns == 0) {
        server.finished_ns = now_ns();
        finish(server.streamed);
    }
    return Take::taken;
}

// The stream's sender: it sends until the lanes run out, then again from
// the writable event (the client loop's thread). Only one of the two runs
// at a time: writable follows a refusal, after which the main thread sends
// no more.
// A refused send finishes the stream's wait.
struct LayerSource final {
    Loop* loop{nullptr};
    std::atomic<u32>* streamed{nullptr};
    StreamId stream{};
    Byte chunk[chunk_bytes]{};
    std::atomic<u64> sent{0};
    std::atomic<bool> failed{false};
};

void source_send(LayerSource& source) {
    u64 sent = source.sent.load(std::memory_order_acquire);
    while (sent < stream_bytes) {
        const SendResult result = (*source.loop).send(source.stream, View<Byte>(source.chunk, chunk_bytes));
        if (result == SendResult::would_block) break;
        if (result != SendResult::accepted) {
            source.failed.store(true, std::memory_order_relaxed);
            finish(*source.streamed);
            break;
        }
        sent += chunk_bytes;
    }
    source.sent.store(sent, std::memory_order_release);
}

void source_writable(void* const context, const StreamId stream) noexcept {
    static_cast<void>(stream);
    source_send(*static_cast<LayerSource*>(context));
}

// A name for this process's endpoint `index`, in `name`; its text in
// `text`.
bool endpoint_name(char (&name)[128], const u32 index, TextView& text) {
#if defined(_WIN32)
    const int length = std::snprintf(name, sizeof name, "stxlib-io-bench-%llu-%u",
                                     static_cast<unsigned long long>(stxlib::process_id()), index);
#else
    const int length = std::snprintf(name, sizeof name, "/tmp/stxlib-io-bench-%llu-%u.sock",
                                     static_cast<unsigned long long>(stxlib::process_id()), index);
#endif
    if (length <= 0 || static_cast<usize>(length) >= sizeof name) return false;
    const OperationResult<TextView> validated = stxlib::validate_utf8(name, static_cast<usize>(length));
    if (validated.failed()) return false;
    text = *validated.value();
    return true;
}

// Connects to `name`, retrying while the endpoint is not yet taking
// connections (a second at most).
bool connect_retrying(Loop& loop, const TextView name, const StreamOptions& options, const StreamEvents& events,
                      StreamId& stream) {
    for (u32 attempt = 0; attempt < 1000; ++attempt) {
        OperationResult<StreamId> connected = loop.connect_local(name, options, events);
        if (connected.succeeded()) {
            stream = *connected.value();
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

u64 loop_calls(const LoopProgress& progress) {
    const u64 result = progress.system_calls + progress.wakes;
    return result;
}

void layer_rows(Row& row) {
    // LoopThread moves by construction only (its move assignment is deleted).
    OperationResult<LoopThread> client_started = LoopThread::start(LoopLimits{}, UiWake{});
    OperationResult<LoopThread> server_started = LoopThread::start(LoopLimits{}, UiWake{});
    if (client_started.failed() || server_started.failed()) return;
    LoopThread client_thread = static_cast<OperationResult<LoopThread>&&>(client_started).take_value();
    LoopThread server_thread = static_cast<OperationResult<LoopThread>&&>(server_started).take_value();
    Loop& client_loop = client_thread.loop();
    Loop& server_loop = server_thread.loop();
    std::vector<i64> samples;
    samples.reserve(round_trips);
    LayerClient client;
    client.loop = &client_loop;
    client.samples = &samples;
    fill(client.request, request_bytes, 'q');
    LayerServer server;
    server.loop = &server_loop;
    server.client_done = &client.done;
    fill(server.reply, reply_bytes, 'r');

    // Two listeners: newline-framed requests, and the byte stream.
    char names[2][128];
    TextView texts[2];
    if (!endpoint_name(names[0], 0, texts[0]) || !endpoint_name(names[1], 1, texts[1])) return;
    ListenerOptions requests;
    requests.stream_events = StreamEvents{&server, &server_request, nullptr, nullptr};
    ListenerOptions bytes;
    bytes.stream.framing = Framing::bytes;
    bytes.stream_events = StreamEvents{&server, &server_bytes, nullptr, nullptr};
    OperationResult<ListenerId> listening = server_loop.listen_local(texts[0], requests);
    OperationResult<ListenerId> streaming = server_loop.listen_local(texts[1], bytes);
    if (listening.failed() || streaming.failed()) return;
    StreamId asking{};
    const StreamEvents client_events{&client, &client_reply, nullptr, nullptr};
    if (!connect_retrying(client_loop, texts[0], StreamOptions{}, client_events, asking)) return;
    LayerSource source;
    source.loop = &client_loop;
    source.streamed = &server.streamed;
    std::memset(source.chunk, 'b', sizeof source.chunk);
    StreamOptions source_options;
    source_options.framing = Framing::bytes;
    const StreamEvents source_events{&source, nullptr, &source_writable, nullptr};
    if (!connect_retrying(client_loop, texts[1], source_options, source_events, source.stream)) return;

    // Idle: both connections open, nothing sent. Let the accepts settle.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const LoopProgress idle_client = client_loop.progress();
    const LoopProgress idle_server = server_loop.progress();
    const Usage idle_before = usage_now();
    std::this_thread::sleep_for(std::chrono::milliseconds(idle_milliseconds));
    const Usage idle = usage_since(idle_before);
    const u64 idle_wakes =
        (client_loop.progress().wakes - idle_client.wakes) + (server_loop.progress().wakes - idle_server.wakes);
    row.idle_wakeups_per_second = per(static_cast<double>(idle_wakes), idle_milliseconds / 1000.0);
    row.idle_switches_per_second = switches_per(idle.switches, idle_milliseconds / 1000.0);

    // Round trips. The warm-up runs inside the same chain of events, so the
    // counters are read around the whole chain and scaled by its length.
    const LoopProgress client_before = client_loop.progress();
    const LoopProgress server_before = server_loop.progress();
    const Usage before = usage_now();
    send_request(client, asking);
    wait_for_finish(client.done);
    const Usage used = usage_since(before);
    const u64 calls = (loop_calls(client_loop.progress()) - loop_calls(client_before)) +
                      (loop_calls(server_loop.progress()) - loop_calls(server_before));
    const u64 wakes =
        (client_loop.progress().wakes - client_before.wakes) + (server_loop.progress().wakes - server_before.wakes);
    const bool round_trips_done = !client.failed && !server.failed.load(std::memory_order_relaxed);
    if (round_trips_done) {
        const double all = static_cast<double>(warm_up + round_trips);
        const double messages = 2.0 * all;
        row.round_trip = summarize(samples);
        row.syscalls_per_message = per(static_cast<double>(calls), messages);
        row.wakeups_per_message = per(static_cast<double>(wakes), messages);
        row.switches_per_message = switches_per(used.switches, messages);
        row.cpu_us_per_round_trip = per(static_cast<double>(used.cpu_ns) / 1000.0, all);
    }

    // The stream.
    const Usage stream_before = usage_now();
    const i64 started = now_ns();
    source_send(source);
    wait_for_finish(server.streamed);
    const Usage stream_used = usage_since(stream_before);
    if (round_trips_done && !source.failed.load(std::memory_order_relaxed)) {
        const double megabytes = static_cast<double>(stream_bytes) / 1e6;
        const double seconds = static_cast<double>(server.finished_ns - started) / 1e9;
        row.megabytes_per_second = per(megabytes, seconds);
        row.cpu_ms_per_megabyte = per(static_cast<double>(stream_used.cpu_ns) / 1e6, megabytes);
        row.complete = true;
    }
    Stopping client_stopping = client_thread.stop();
    static_cast<void>(client_stopping.join());
    Stopping server_stopping = server_thread.stop();
    static_cast<void>(server_stopping.join());
}

// ---- Reporting ----

void print_switches(const double value) {
    if (value < 0) {
        std::printf(" %9s", "n/a");
    } else {
        std::printf(" %9.3f", value);
    }
}

void print_row(const Row& row) {
    if (!row.complete) {
        std::printf("%-9s did not complete (a host call failed)\n", row.path);
        return;
    }
    std::printf("%-9s %8.2f %8.2f %8.2f %9.3f %9.3f", row.path, row.round_trip.p50_us, row.round_trip.p99_us,
                row.round_trip.p999_us, row.syscalls_per_message, row.wakeups_per_message);
    print_switches(row.switches_per_message);
    std::printf(" %9.2f %9.1f %9.3f %9.2f", row.cpu_us_per_round_trip, row.megabytes_per_second,
                row.cpu_ms_per_megabyte, row.idle_wakeups_per_second);
    print_switches(row.idle_switches_per_second);
    std::printf("\n");
}

void print_residual(const Row& layer, const Row& pipes) {
    if (!layer.complete || !pipes.complete) {
        std::printf("residual io_layer-pipes: n/a (a path did not complete)\n");
        return;
    }
    std::printf("residual io_layer-pipes: rtt p50 %+.2f us, p99 %+.2f us, p99.9 %+.2f us; syscalls/msg %+.3f; "
                "wakeups/msg %+.3f; cpu/rt %+.2f us; MB/s %+.1f; cpu/MB %+.3f ms; idle wakeups/s %+.2f\n",
                layer.round_trip.p50_us - pipes.round_trip.p50_us, layer.round_trip.p99_us - pipes.round_trip.p99_us,
                layer.round_trip.p999_us - pipes.round_trip.p999_us,
                layer.syscalls_per_message - pipes.syscalls_per_message,
                layer.wakeups_per_message - pipes.wakeups_per_message,
                layer.cpu_us_per_round_trip - pipes.cpu_us_per_round_trip,
                layer.megabytes_per_second - pipes.megabytes_per_second,
                layer.cpu_ms_per_megabyte - pipes.cpu_ms_per_megabyte,
                layer.idle_wakeups_per_second - pipes.idle_wakeups_per_second);
}

} // namespace

int main() {
    std::printf("stxlib io bench: request %zu B, reply %zu B, %u round trips after %u warm-up; "
                "stream %llu MiB in %zu B writes; idle %d ms\n",
                request_bytes, reply_bytes, round_trips, warm_up,
                static_cast<unsigned long long>(stream_bytes / (1024 * 1024)), chunk_bytes, idle_milliseconds);
    std::printf("%-9s %8s %8s %8s %9s %9s %9s %9s %9s %9s %9s %9s\n", "path", "p50 us", "p99 us", "p99.9 us",
                "sys/msg", "wake/msg", "csw/msg", "cpu us/rt", "MB/s", "cpu ms/MB", "idle wk/s", "idle cs/s");
    Row pipes;
    pipes.path = "pipes";
    pipe_round_trips(pipes);
    if (pipes.complete) pipe_stream(pipes);
    print_row(pipes);
    Row layer;
    layer.path = "io_layer";
    layer_rows(layer);
    print_row(layer);
    print_residual(layer, pipes);
    const int result = pipes.complete && layer.complete ? 0 : 1;
    return result;
}

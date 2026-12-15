// stxdiag: the test host's screen and input diagnostics, over SSH (the
// owner's checklist, 2026-12-15: any HDMI monitor or the touch panel works
// when plugged in, before or after boot; the base system has no evdev
// tool).
//
//   stxdiag devices          every evdev node with its name, every framebuffer with its size
//   stxdiag input <node>     the node's events, one line each, until interrupted
//                            (e.g. stxdiag input /dev/input/event0: touch the panel)
//
// Lines:
//   input <node> name="<name>" | input <node> unavailable errno=<n>
//   fb <node> width=<n> height=<n> depth=<n> | fb <node> unavailable errno=<n>
//   event time=<s>.<us> type=<n> code=<n> value=<n>
//
// The nodes are shown only when the device ruleset shows them (the test
// host's configuration, appliance/disk/testhost-appliance.conf, [devices]).
// System calls: open, ioctl (EVIOCGNAME, FBIOGTYPE), read, close.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <dev/evdev/input.h>
#include <fcntl.h>
#include <sys/fbio.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {

constexpr int nodes_max = 16;

void show_input(const char* node) noexcept {
    const int descriptor = open(node, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (descriptor < 0) {
        if (errno != ENOENT) {
            std::printf("input %s unavailable errno=%d\n", node, errno);
        }
        return;
    }
    char name[256] = {};
    if (ioctl(descriptor, EVIOCGNAME(sizeof(name) - 1u), name) < 0) {
        std::printf("input %s unavailable errno=%d\n", node, errno);
    } else {
        std::printf("input %s name=\"%s\"\n", node, name);
    }
    (void)close(descriptor);
}

void show_framebuffer(const char* node) noexcept {
    const int descriptor = open(node, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        if (errno != ENOENT) {
            std::printf("fb %s unavailable errno=%d\n", node, errno);
        }
        return;
    }
    fbtype type{};
    if (ioctl(descriptor, FBIOGTYPE, &type) < 0) {
        std::printf("fb %s unavailable errno=%d\n", node, errno);
    } else {
        std::printf("fb %s width=%d height=%d depth=%d\n", node, type.fb_width, type.fb_height, type.fb_depth);
    }
    (void)close(descriptor);
}

[[nodiscard]] int devices() noexcept {
    char node[64];
    for (int index = 0; index < nodes_max; index += 1) {
        (void)std::snprintf(node, sizeof(node), "/dev/input/event%d", index);
        show_input(node);
    }
    for (int index = 0; index < 4; index += 1) {
        (void)std::snprintf(node, sizeof(node), "/dev/fb%d", index);
        show_framebuffer(node);
    }
    (void)std::fflush(stdout);
    return 0;
}

[[nodiscard]] int input(const char* node) noexcept {
    const int descriptor = open(node, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        std::printf("input %s unavailable errno=%d\n", node, errno);
        return 1;
    }
    for (;;) {
        input_event event{};
        // stxc-wait: host-unbounded an evdev node's next event, until the operator interrupts stxdiag input
        const ssize_t got = read(descriptor, &event, sizeof(event));
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got != static_cast<ssize_t>(sizeof(event))) {
            std::printf("input %s ended errno=%d\n", node, got < 0 ? errno : 0);
            (void)close(descriptor);
            return 1;
        }
        std::printf("event time=%jd.%06jd type=%u code=%u value=%d\n", static_cast<intmax_t>(event.time.tv_sec),
                    static_cast<intmax_t>(event.time.tv_usec), static_cast<unsigned int>(event.type),
                    static_cast<unsigned int>(event.code), static_cast<int>(event.value));
        (void)std::fflush(stdout);
    }
}

}  // namespace

int main(int count, char** arguments) {
    if (count == 2 && std::strcmp(arguments[1], "devices") == 0) {
        return devices();
    }
    if (count == 3 && std::strcmp(arguments[1], "input") == 0) {
        return input(arguments[2]);
    }
    std::fputs("usage: stxdiag devices | input <node>\n", stderr);
    return 2;
}

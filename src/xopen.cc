// xopen — open a web address, a file or a folder from the command line, as a click on it
// would: in the desktop's Browser, in the app for that kind of file, in Files.
//
//   xopen https://example.com/
//   xopen report.pdf
//   xopen .
//
// (A file:// address is that file; a mailto: one is a new message in Mail. Chromium has it as
// its xdg-open: what "Open" and "Show in folder" do to a download.)
//
// Terminal sessions have BROWSER set to this, so programs that open a browser
// (Claude Code's sign-in, xdg-open, git's web views) open it on this desktop. It asks
// the shell over XBus to launch the app with the address, as apps do; it has no more
// rights than that.

#include "shared/protocol.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

// The path in a file:// address, or "" if it's another computer's, or no path at all.
static std::string pathIn(std::string_view url) {
    url.remove_prefix(std::strlen("file://"));
    if (url.starts_with("localhost/")) url.remove_prefix(std::strlen("localhost"));
    if (!url.starts_with('/')) return {};
    std::string out;
    for (size_t i = 0; i < url.size(); ++i) {
        if (url[i] != '%') { out += url[i]; continue; }
        if (i + 2 >= url.size() || !std::isxdigit(static_cast<unsigned char>(url[i + 1])) || !std::isxdigit(static_cast<unsigned char>(url[i + 2]))) return {};
        const char c = static_cast<char>(std::strtol(std::string(url.substr(i + 1, 2)).c_str(), nullptr, 16));
        if (!c) return {};
        out += c;
        i += 2;
    }
    return out;
}

// Asks the shell to open `what` in `app` ("file": the one for its kind).
static int ask(const char* app, const std::string& what, const char* said) {
    fbx::shared::ShellLaunchRequest req{};
    std::strncpy(req.app_id_, app, sizeof(req.app_id_) - 1);
    int beside = -1;                       // (what's too long for the request goes beside it)
    if (what.size() < sizeof(req.file_path_)) {
        std::memcpy(req.file_path_, what.data(), what.size());
    } else {
        beside = ::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
        if (beside < 0 || ::ftruncate(beside, static_cast<off_t>(what.size() + 1)) != 0 ||
            ::pwrite(beside, what.c_str(), what.size() + 1, 0) != static_cast<ssize_t>(what.size() + 1)) return 1;
    }
    fbx::shared::XBusMessage msg{};
    msg.magic_ = fbx::shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.Shell", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(fbx::shared::ShellOpcode::LaunchWithFile);
    std::memcpy(msg.payload_, &req, sizeof(req));

    const char* path = std::getenv("XBUS_SOCKET");
    if (!path || !*path) path = "/tmp/freebsdx.sock";
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (s < 0) return 1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
        std::fprintf(stderr, "xopen: the desktop isn't running here (%s); open it yourself:\n%s\n", path, said);
        ::close(s);
        return 1;
    }
    iovec part{&msg, sizeof msg};
    msghdr all{};
    all.msg_iov = &part;
    all.msg_iovlen = 1;
    alignas(cmsghdr) char room[CMSG_SPACE(sizeof(int))]{};
    if (beside >= 0) {
        all.msg_control = room;
        all.msg_controllen = sizeof room;
        cmsghdr* c = CMSG_FIRSTHDR(&all);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(c), &beside, sizeof(int));
    }
    const ssize_t sent = ::sendmsg(s, &all, MSG_EOR);
    ::close(s);
    return sent == static_cast<ssize_t>(sizeof msg) ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] == '\0' || argv[1][0] == '-') {
        std::fprintf(stderr, "usage: xopen <web address, file or folder>\n");
        return 2;
    }
    const std::string target = argv[1];
    if (!target.starts_with("https://") && !target.starts_with("http://")) {
        if (target.starts_with("mailto:")) return ask("com.freebsdx.mail", target, argv[1]);
        const std::string named = target.starts_with("file://") ? pathIn(target) : target;
        char whole[PATH_MAX];              // (the shell isn't in this folder)
        if (named.empty() || !::realpath(named.c_str(), whole)) {
            std::fprintf(stderr, "xopen: %s: %s\n", argv[1], named.empty() ? "that can't be opened here" : std::strerror(errno));
            return 2;
        }
        return ask("file", whole, argv[1]);
    }
    // Claude's own sites check the browser (Cloudflare) in a way only Chromium passes:
    // those go straight to the Browser's Chromium. Claude Code's sign-in is one.
    std::string host = target.substr(target.find("//") + 2);
    host = host.substr(0, host.find_first_of("/?#:"));
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto under = [&](std::string_view domain) {
        return host == domain || (host.size() > domain.size() && host.ends_with(domain) && host[host.size() - domain.size() - 1] == '.');
    };
    const bool chromium = under("claude.ai") || under("claude.com") || under("anthropic.com");

    std::string what = target;
    const size_t prefix = chromium ? 9 : 0;   // "chromium:"
    if (what.size() + prefix >= sizeof(fbx::shared::ShellLaunchRequest::file_path_)) {
        // Longer than the request holds (a sign-in address is): a page that goes on
        // to it, opened instead.
        char path[] = "/tmp/xopen-XXXXXX.html";
        const int fd = ::mkstemps(path, 5);
        if (fd < 0) return 1;
        std::string esc;
        for (const char c : target) {
            if (c == '&') esc += "&amp;";
            else if (c == '"') esc += "&quot;";
            else if (c == '<') esc += "&lt;";
            else esc += c;
        }
        const std::string page = "<!doctype html><meta charset=utf-8><meta http-equiv=\"refresh\" content=\"0; url=" + esc +
                                 "\"><title>Opening…</title><p>Opening <a href=\"" + esc + "\">" + esc + "</a>…";
        const bool written = ::write(fd, page.data(), page.size()) == static_cast<ssize_t>(page.size());
        ::fchmod(fd, 0644);   // (the browser reads it as another process)
        ::close(fd);
        if (!written) return 1;
        what = path;
    }
    if (chromium) what = "chromium:" + what;
    return ask("com.freebsdx.browser", what, argv[1]);
}

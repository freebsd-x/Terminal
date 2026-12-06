// fbx-open — open a web address from the command line in the desktop's Browser, as
// a link clicked in an app would.
//
//   fbx-open https://example.com/
//
// Terminal sessions have BROWSER set to this, so programs that open a browser
// (Claude Code's sign-in, xdg-open, git's web views) open it on this desktop. It asks
// the shell over XBus to launch the app with the address, as apps do; it has no more
// rights than that.

#include "shared/protocol.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] == '\0' || argv[1][0] == '-') {
        std::fprintf(stderr, "usage: fbx-open <web address>\n");
        return 2;
    }
    const std::string target = argv[1];
    if (!target.starts_with("https://") && !target.starts_with("http://")) {
        std::fprintf(stderr, "fbx-open: only web addresses (http, https) for now\n");
        return 2;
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

    fbx::shared::ShellLaunchRequest req{};
    std::string what = target;
    const size_t prefix = chromium ? 9 : 0;   // "chromium:"
    if (what.size() + prefix >= sizeof(req.file_path_)) {
        // Longer than the request holds (a sign-in address is): a page that goes on
        // to it, opened instead.
        char path[] = "/tmp/fbx-open-XXXXXX.html";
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
    std::strncpy(req.app_id_, "com.freebsdx.browser", sizeof(req.app_id_) - 1);
    std::memcpy(req.file_path_, what.data(), what.size());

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
        std::fprintf(stderr, "fbx-open: the desktop isn't running here (%s); open it yourself:\n%s\n", path, argv[1]);
        ::close(s);
        return 1;
    }
    const ssize_t sent = ::send(s, &msg, sizeof msg, MSG_EOR);
    ::close(s);
    return sent == static_cast<ssize_t>(sizeof msg) ? 0 : 1;
}

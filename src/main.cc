// Terminal.xapp — tmux-style terminal multiplexer for FreeBSD-X
//
// Layout:
//   Tab bar, the window's title bar too: [session-1 ×] [session-2 ×] [+ New] ... [⊟ H] [⊞ V] [✕]
//   Pane area (flex): one or two TerminalWidget panes (H or V split)
//
// Features:
//   • Each visible pane is attached to a TerminalService session (PTY in compositor)
//   • Sessions survive the window closing (DetachSession keeps the PTY alive); a tab
//     that is closed ends its session
//   • On restart: ListSessions → reattach to existing sessions
//   • Tab bar: one tab per known session; click to focus primary pane
//   • Horizontal split (⊟): primary left, secondary right
//   • Vertical split (⊞): primary top, secondary bottom
//   • Ctrl+Shift+C/V: clipboard copy/paste (Ctrl+C and Ctrl+V stay the program's);
//     the right button's menu: Copy, Paste, Select all, Find
//   • Ctrl+Shift+F: find in the scrollback (Enter/Up older, Shift+Enter/Down newer)
//   • Ctrl+Shift+N: new session
//   • Ctrl+Shift+W: close the current tab (its session ends, as with its ×)
//   • Ctrl+Tab / Ctrl+Shift+Tab, Ctrl+Page Down / Up: the next tab / the one before
//   • Ctrl+Shift+arrows, with two panes: move the divider between them
//   • Session rename: double-click tab (TextInputWidget overlay)

#include "shared/ime_text.h"
#include <cstdio>
#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/translator.h"
#include "xkit/render_node.h"
#include "xkit/xbus_client.h"
#include "xkit/clipboard.h"
#include "xkit/menu.h"
#include "xkit/app_settings.h"
#include "shared/protocol.h"
#include "shared/logger.h"
#include "xrender/font_manager.h"
#include "terminal_view.h"
#include <iostream>
#include <vector>
#include <string>
#include <deque>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <chrono>
#include <cmath>

using namespace fbx::xkit;
using namespace fbx::shared;
using namespace fbx::termview;

// ── Session model ─────────────────────────────────────────────────────────────

struct SessionInfo {
    uint32_t    id{0};
    std::string name;
    bool        attached{false};   // currently attached in a pane
};

// ── Global state ──────────────────────────────────────────────────────────────

static XBusClient*            g_xbus          = nullptr;
static std::vector<SessionInfo> g_sessions;
static uint32_t               g_primary_id    = 0;    // session in pane 0
static std::function<void()>  g_begin_rename;         // Ctrl+Shift+R: open the rename field
static uint32_t               g_secondary_id  = 0;    // session in pane 1 (or 0 = no split)

// Rebuild hooks (set after widget creation in main)
static std::function<void()>  g_rebuild_tabs;
static std::function<void()>  g_rebuild_panes;

enum class SplitMode { Single, Horizontal, Vertical };
static SplitMode g_split = SplitMode::Single;

// Split position (fraction given to pane 0) and live references to the two panes
// so a splitter drag can adjust their flex-grow in place — without rebuilding the
// pane tree, which would detach the splitter mid-drag and drop its capture.
static float g_split_ratio = 0.5f;
static std::shared_ptr<fbx::xkit::Widget> g_pane0_w, g_pane1_w;
static void moveDivider(float r) {
    g_split_ratio = r;
    if (g_pane0_w) g_pane0_w->setFlexGrow(r);
    if (g_pane1_w) g_pane1_w->setFlexGrow(1.0f - r);
}

// ── XBus helpers ──────────────────────────────────────────────────────────────

[[maybe_unused]] static void xbus_call(uint32_t opcode, const void* payload, size_t size,
                       std::function<void(const XBusMessage&)> cb = nullptr) {
    if (!g_xbus) return;
    XBusMessage msg{};
    msg.magic_ = XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.Terminal",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = opcode;
    if (payload && size)
        std::memcpy(msg.payload_, payload, std::min(size, sizeof(msg.payload_)));
    g_xbus->Call("com.freebsdx.Terminal", opcode,
                 {reinterpret_cast<const uint8_t*>(payload ? payload : msg.payload_),
                  payload ? size : 0},
                 cb ? [cb](const XBusMessage& r){ cb(r); } : XBusClient::ResponseCallback{});
}

// No shell was given: this account doesn't administer the computer.
static bool g_for_administrators = false;

// Create a new session via TerminalService, then call done_cb(id, name).
static void createSession(const std::string& name, uint16_t cols, uint16_t rows,
                           std::function<void(uint32_t, std::string)> done_cb) {
    if (!g_xbus) { done_cb(0, ""); return; }
    TerminalCreateRequest req{};
    std::strncpy(req.name_, name.c_str(), sizeof(req.name_) - 1);
    req.cols_ = cols ? cols : 80;
    req.rows_ = rows ? rows : 24;
    g_xbus->Call("com.freebsdx.Terminal",
                 static_cast<uint32_t>(TerminalOpcode::CreateSession),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                 [done_cb](const XBusMessage& resp) {
                     TerminalSessionReady ready{};
                     std::memcpy(&ready, resp.payload_, sizeof(ready));
                     ready.name_[sizeof(ready.name_) - 1] = '\0';
                     if (!ready.id_ && ready.why_ == kTerminalForAdministrators && !std::exchange(g_for_administrators, true) && g_rebuild_panes)
                         g_rebuild_panes();
                     done_cb(ready.id_, ready.name_);
                 });
}

static void attachSession(uint32_t id) {
    if (!g_xbus || !id) return;
    TerminalSessionIdRequest req{};
    req.session_id_ = id;
    g_xbus->Call("com.freebsdx.Terminal",
                 static_cast<uint32_t>(TerminalOpcode::AttachSession),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                 nullptr);
}

static void detachSession(uint32_t id) {
    if (!g_xbus || !id) return;
    TerminalSessionIdRequest req{};
    req.session_id_ = id;
    g_xbus->Call("com.freebsdx.Terminal",
                 static_cast<uint32_t>(TerminalOpcode::DetachSession),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                 nullptr);
}

static void destroySession(uint32_t id) {
    if (!g_xbus || !id) return;
    TerminalSessionIdRequest req{};
    req.session_id_ = id;
    g_xbus->Call("com.freebsdx.Terminal",
                 static_cast<uint32_t>(TerminalOpcode::DestroySession),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                 nullptr);
}

static void renameSession(uint32_t id, const std::string& name) {
    if (!g_xbus || !id) return;
    TerminalRenameRequest req{};
    req.session_id_ = id;
    std::strncpy(req.name_, name.c_str(), sizeof(req.name_) - 1);
    g_xbus->Call("com.freebsdx.Terminal",
                 static_cast<uint32_t>(TerminalOpcode::RenameSession),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                 nullptr);
}

static void showSession(uint32_t id);
static bool sessionEnded(uint32_t sid);

// A tab closed by the person: its session ends (the shell and what runs in it), and it is
// gone as when the shell ends itself. Only detached, it came back as one more tab at every
// start of the Terminal.
static void closeTab(uint32_t sid) {
    destroySession(sid);
    (void)sessionEnded(sid);
}

// A key in a pane that's the Terminal's own: its tabs, its panes and the line between them.
static bool paneKey(TerminalWidget& term, const InputMessage& ev) {
    const int32_t key   = ev.value_a_;
    const bool    ctrl  = (ev.modifiers_ & 2) != 0;
    const bool    shift = (ev.modifiers_ & 1) != 0;
    // Ctrl+Shift+N — new session
    if (ctrl && shift && key == 49) {
        createSession("", 80, 24, [](uint32_t id, const std::string& name) {
            if (!id) return;
            g_sessions.push_back({id, name, true});
            g_primary_id = id;
            if (g_rebuild_tabs)  g_rebuild_tabs();
            if (g_rebuild_panes) g_rebuild_panes();
        });
        return true;
    }
    // Ctrl+Shift+R — rename the current session
    if (ctrl && shift && key == 19) {
        if (g_begin_rename) g_begin_rename();
        return true;
    }
    // Ctrl+Shift+W: this pane's tab closed, as by its ×.
    if (ctrl && shift && key == 17) {
        // (After this key: the pane that hears it goes with the tab.)
        if (const uint32_t sid = term.sessionId()) XApplication::post([sid] { closeTab(sid); });
        return true;
    }
    // Ctrl+Tab and Ctrl+Page Down: the next tab; with Shift, and Ctrl+Page Up: the one before.
    // Round from the last to the first.
    if (ctrl && !(ev.modifiers_ & (4 | 8)) && (key == 15 || ((key == 104 || key == 109) && !shift))) {
        const auto now = std::find_if(g_sessions.begin(), g_sessions.end(),
                                      [](const SessionInfo& s) { return s.id == g_primary_id; });
        if (now != g_sessions.end() && g_sessions.size() > 1) {
            const size_t n = g_sessions.size(), at = static_cast<size_t>(now - g_sessions.begin());
            const bool back = key == 104 || (key == 15 && shift);
            showSession(g_sessions[(at + (back ? n - 1 : 1)) % n].id);
        }
        return true;
    }

    // Ctrl+Shift+arrows, along the split — move the divider. (Those across it, and all of
    // them with one pane, are the program's.)
    if (ctrl && shift && !(ev.modifiers_ & (4 | 8)) &&
        ((g_split == SplitMode::Horizontal && (key == 105 || key == 106)) || (g_split == SplitMode::Vertical && (key == 103 || key == 108)))) {
        moveDivider(std::clamp(g_split_ratio + (key == 105 || key == 103 ? -0.05f : 0.05f), 0.1f, 0.9f));
        XApplication::requestFrame();
        return true;
    }
    return false;
}

// ── Pane state ────────────────────────────────────────────────────────────────

// Live TerminalWidget instances indexed by session_id.
static std::unordered_map<uint32_t, std::shared_ptr<TerminalWidget>> g_pane_widgets;

// The session `sid` is gone (its shell ended): its tab and pane go, the next one is
// shown. True if it was the last, and the window is closing.
static bool sessionEnded(uint32_t sid) {
    const auto was = std::find_if(g_sessions.begin(), g_sessions.end(),
                                  [sid](const SessionInfo& s) { return s.id == sid; });
    if (was == g_sessions.end()) return false;   // (another Terminal's)
    g_sessions.erase(was);
    g_pane_widgets.erase(sid);
    if (g_sessions.empty()) {
        XApplication::closeWindow();
        return true;
    }
    if (g_secondary_id == sid) {
        g_secondary_id = 0;
        g_split = SplitMode::Single;
    }
    if (g_primary_id == sid) {
        // The split's other side becomes the whole, else the first tab.
        g_primary_id = g_secondary_id ? g_secondary_id : g_sessions.front().id;
        g_secondary_id = 0;
        g_split = SplitMode::Single;
        attachSession(g_primary_id);
    }
    if (g_rebuild_tabs)  g_rebuild_tabs();
    if (g_rebuild_panes) g_rebuild_panes();
    return false;
}

static std::shared_ptr<TerminalWidget> getOrMakePaneWidget(uint32_t session_id) {
    auto it = g_pane_widgets.find(session_id);
    if (it != g_pane_widgets.end()) return it->second;
    auto w = std::make_shared<TerminalWidget>(session_id);
    w->onKey = paneKey;
    w->takesKeyboard = [](TerminalWidget& t) { return t.sessionId() == g_primary_id; };
    g_pane_widgets[session_id] = w;
    return w;
}

// ── Session name helper ───────────────────────────────────────────────────────

// The tab row's height; the desktop draws the window's buttons at its right end.
constexpr float kTabBarHeight = 40.0f;

// Show a session in the main pane, as a click on its tab does. (The one there before
// stays attached: what it prints meanwhile is there when it's shown again.)
static void showSession(uint32_t id) {
    if (id == 0 || id == g_primary_id) return;
    if (id == g_secondary_id) std::swap(g_primary_id, g_secondary_id);   // the split's other side
    else {
        if (!g_pane_widgets.contains(id)) attachSession(id);
        g_primary_id = id;
    }
    if (g_rebuild_tabs)  g_rebuild_tabs();
    if (g_rebuild_panes) g_rebuild_panes();
    if (auto it = g_pane_widgets.find(id); it != g_pane_widgets.end())
        XApplication::post([w = it->second] { (void)XApplication::focusWidget(w); });
}

// A tab's width: they share what the row has room for.
static float tabWidth() {
    int w = 0, h = 0;
    XApplication::windowSize(w, h);
    constexpr float kOthers = 190.0f, kToDragBy = 80.0f;   // the row's buttons, and some empty bar
    const float room = static_cast<float>(w > 0 ? w : 1200) - XApplication::titleButtonsWidth() - kOthers - kToDragBy;
    return std::clamp(std::floor(room / static_cast<float>(std::max<size_t>(1, g_sessions.size()))), 56.0f, 180.0f);
}

// A name cut to about `width` pixels of 12 px text, with "…" if it was longer.
static std::string shortened(const std::string& name, float width) {
    float used = 0.0f;
    size_t fits = 0;   // what still has room for the "…"
    for (size_t i = 0; i < name.size();) {
        const auto b = static_cast<unsigned char>(name[i]);
        const size_t len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
        used += len >= 3 ? 12.0f : 7.0f;
        if (used > width) return name.substr(0, fits) + "…";
        i = std::min(i + len, name.size());
        if (used + 12.0f <= width) fits = i;
    }
    return name;
}

static std::string sessionName(uint32_t id) {
    for (const auto& s : g_sessions)
        if (s.id == id) return s.name;
    return "session-" + std::to_string(id);
}

// ── Main ──────────────────────────────────────────────────────────────────────

// Run the script `path` with sh in session `id`, typed into its shell as if by
// hand: the shell stays when it ends, so what it said can still be read.
static void runScript(uint32_t id, const std::string& path) {
    std::string cmd = "sh '";
    for (char c : path) cmd += c == '\'' ? std::string("'\\''") : std::string(1, c);
    cmd += "'\n";
    sendInput(id, cmd.data(), cmd.size());
}

int main(int argc, char** argv) {
    Logger::init("terminal");

    // --open <script> (a shell script opened from Files / search): run it with
    // sh in a new tab instead of reattaching to the last session.
    std::string script;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--open") { script = argv[i + 1]; break; }
    LOG_INFO("Starting Terminal (multiplexer mode)…");

    // X Hangul Mono's files, opened now: chosen later (the right button's menu, or the saved
    // choice), the sandbox wouldn't let them be.
    fbx::xrender::FontManager::init();
    offerFonts();
    if (fbx::xrender::FontManager::hasXHangulMono())
        for (auto weight : {fbx::xrender::FontWeight::Regular, fbx::xrender::FontWeight::Bold})
            for (auto style : {fbx::xrender::FontStyle::Normal, fbx::xrender::FontStyle::Italic})
                (void)fbx::xrender::FontManager::getFace(fbx::xrender::FontManager::kXHangulMono, weight, style);

    // Asked while it's open (the update notice, a script opened from Files): the
    // script in a new tab, as --open does when it starts.
    XApplication::setOnOpen([](const std::string& what) {
        if (what.empty()) return;
        createSession("", 80, 24, [what](uint32_t id, const std::string& name) {
            if (!id) return;
            g_sessions.push_back({id, name, true});
            g_primary_id = id;
            runScript(id, what);
            if (g_rebuild_tabs)  g_rebuild_tabs();
            if (g_rebuild_panes) g_rebuild_panes();
        });
    });

    // ── Tab bar container ─────────────────────────────────────────────────────
    auto tab_row = std::make_shared<FlexRow>(
        std::vector<std::shared_ptr<Widget>>{});
    tab_row->setFixedSize(0.0f, kTabBarHeight);
    tab_row->setGap(2.0f);
    tab_row->setPadding(4.0f);
    tab_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    tab_row->setBackgroundColor(Color{0.10f, 0.10f, 0.12f, 1.0f});

    // ── Pane container (rebuilt on split change) ──────────────────────────────
    auto pane_container = std::make_shared<FlexColumn>(
        std::vector<std::shared_ptr<Widget>>{});
    pane_container->setFlexGrow(1.0f);
    pane_container->setGap(0.0f);
    pane_container->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 1.0f});

    // ── Rename overlay (shared, shown in tab_row) ─────────────────────────────
    auto rename_input = std::make_shared<TextInputWidget>("");
    rename_input->setPlaceholder(fbx::xkit::tr("Session name…"));
    rename_input->setFixedSize(160.0f, 24.0f);
    rename_input->setVisibility(false);
    auto rename_session_id = std::make_shared<uint32_t>(0);
    g_begin_rename = [=]() {
        for (const auto& s : g_sessions)
            if (s.id == g_primary_id) rename_input->setText(s.name);
        *rename_session_id = g_primary_id;
        rename_input->setVisibility(true);
        (void)XApplication::focusWidget(rename_input);
    };

    // ── Rebuild: tab bar ──────────────────────────────────────────────────────
    g_rebuild_tabs = [=]() {
        tab_row->clearChildren();

        for (const auto& sess : g_sessions) {
            bool active = (sess.id == g_primary_id);
            auto tab_bg  = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{});
            const float width = tabWidth();
            tab_bg->setFixedSize(width, 32.0f);
            tab_bg->setCrossAxisAlignment(CrossAxisAlignment::Center);
            tab_bg->setBorderRadius(6.0f);
            tab_bg->setBackgroundColor(active
                ? Color{0.24f, 0.25f, 0.29f, 1.0f}
                : Color{0.14f, 0.14f, 0.17f, 1.0f});

            auto name_lbl = std::make_shared<TextWidget>(shortened(sess.name, width - 40.0f), 12.0f);
            name_lbl->setColor(active ? Color{1.0f,1.0f,1.0f,1.0f}
                                      : Color{0.72f,0.72f,0.72f,1.0f});

            uint32_t sid = sess.id;

            // Close (×) button: the session ends with its tab.
            auto close_btn = std::make_shared<ButtonWidget>(
                std::make_shared<TextWidget>("×", 10.0f),
                [sid]() { closeTab(sid);
                });
            close_btn->setFixedSize(24.0f, 24.0f);
            close_btn->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 0.0f});

            auto name_btn = std::make_shared<ButtonWidget>(name_lbl, [sid]() { showSession(sid); });
            name_btn->setFixedSize(width - 28.0f, 32.0f);
            name_btn->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 0.0f});
            tab_bg->addChild(name_btn);
            tab_bg->addChild(close_btn);
            tab_row->addChild(tab_bg);
        }

        // Rename input: hidden until Ctrl+Shift+R; Enter commits.
        rename_input->setOnSubmit([=](const std::string& v) {
            if (*rename_session_id && !v.empty()) {
                renameSession(*rename_session_id, v);
                for (auto& s : g_sessions)
                    if (s.id == *rename_session_id) { s.name = v; break; }
            }
            rename_input->setVisibility(false);
            *rename_session_id = 0;
            if (g_rebuild_tabs) g_rebuild_tabs();
            // Back to typing in the terminal, not in the now-hidden field.
            if (auto it = g_pane_widgets.find(g_primary_id); it != g_pane_widgets.end())
                (void)XApplication::focusWidget(it->second);
        });
        // "+ New session" button
        auto new_btn = std::make_shared<ButtonWidget>(
            std::make_shared<TextWidget>(fbx::xkit::tr("+ New"), 11.0f),
            []() {
                createSession("", 80, 24, [](uint32_t id, const std::string& name) {
                    if (!id) return;
                    g_sessions.push_back({id, name, true});
                    g_primary_id = id;
                    if (g_rebuild_tabs)  g_rebuild_tabs();
                    if (g_rebuild_panes) g_rebuild_panes();
                });
            });
        // As wide as its words are, which are longer in Korean and with larger text.
        new_btn->setFixedSize(std::max(56.0f, std::ceil(fbx::xrender::FontManager::measureText(fbx::xkit::tr("+ New"), 11.0f * fbx::xkit::textScale())) + 16.0f), 24.0f);
        new_btn->setBackgroundColor(Color{0.20f, 0.22f, 0.26f, 1.0f});
        tab_row->addChild(new_btn);
        tab_row->addChild(rename_input);   // (hidden, its room is the empty bar's)

        // The rest of the bar moves the window.
        auto spacer = std::make_shared<FlexRow>(
            std::vector<std::shared_ptr<Widget>>{});
        spacer->setFlexGrow(1.0f);
        tab_row->addChild(spacer);

        // ⊟ Horizontal split
        auto hsplit_btn = std::make_shared<ButtonWidget>(
            std::make_shared<TextWidget>("⊟ H", 11.0f),
            []() {
                if (g_sessions.empty()) return;
                if (g_split != SplitMode::Single) {          // the same two, the other way
                    if (g_split != SplitMode::Horizontal && g_rebuild_panes) {
                        g_split = SplitMode::Horizontal;
                        g_rebuild_panes();
                    }
                    return;
                }
                // Find a session that is not primary
                for (const auto& s : g_sessions) {
                    if (s.id != g_primary_id) {
                        g_secondary_id = s.id;
                        break;
                    }
                }
                if (!g_secondary_id) {
                    // Create a new session for the split
                    createSession("", 80, 24, [](uint32_t id, const std::string& name) {
                        if (!id) return;
                        g_sessions.push_back({id, name, true});
                        g_secondary_id = id;
                        attachSession(id);
                        g_split = SplitMode::Horizontal;
                        if (g_rebuild_tabs)  g_rebuild_tabs();
                        if (g_rebuild_panes) g_rebuild_panes();
                    });
                    return;
                }
                attachSession(g_secondary_id);
                g_split = SplitMode::Horizontal;
                if (g_rebuild_tabs)  g_rebuild_tabs();
                if (g_rebuild_panes) g_rebuild_panes();
            });
        hsplit_btn->setFixedSize(42.0f, 24.0f);
        hsplit_btn->setBackgroundColor(Color{0.18f, 0.20f, 0.24f, 1.0f});

        // ⊞ Vertical split
        auto vsplit_btn = std::make_shared<ButtonWidget>(
            std::make_shared<TextWidget>("⊞ V", 11.0f),
            []() {
                if (g_sessions.empty()) return;
                if (g_split != SplitMode::Single) {          // the same two, the other way
                    if (g_split != SplitMode::Vertical && g_rebuild_panes) {
                        g_split = SplitMode::Vertical;
                        g_rebuild_panes();
                    }
                    return;
                }
                for (const auto& s : g_sessions) {
                    if (s.id != g_primary_id) {
                        g_secondary_id = s.id;
                        break;
                    }
                }
                if (!g_secondary_id) {
                    createSession("", 80, 24, [](uint32_t id, const std::string& name) {
                        if (!id) return;
                        g_sessions.push_back({id, name, true});
                        g_secondary_id = id;
                        attachSession(id);
                        g_split = SplitMode::Vertical;
                        if (g_rebuild_tabs)  g_rebuild_tabs();
                        if (g_rebuild_panes) g_rebuild_panes();
                    });
                    return;
                }
                attachSession(g_secondary_id);
                g_split = SplitMode::Vertical;
                if (g_rebuild_tabs)  g_rebuild_tabs();
                if (g_rebuild_panes) g_rebuild_panes();
            });
        vsplit_btn->setFixedSize(42.0f, 24.0f);
        vsplit_btn->setBackgroundColor(Color{0.18f, 0.20f, 0.24f, 1.0f});

        // ✕ Remove split
        auto unsplit_btn = std::make_shared<ButtonWidget>(
            std::make_shared<TextWidget>("✕", 11.0f),
            []() {
                if (g_split == SplitMode::Single) return;
                detachSession(g_secondary_id);
                g_secondary_id = 0;
                g_split = SplitMode::Single;
                if (g_rebuild_tabs)  g_rebuild_tabs();
                if (g_rebuild_panes) g_rebuild_panes();
            });
        unsplit_btn->setFixedSize(24.0f, 24.0f);
        unsplit_btn->setBackgroundColor(Color{0.28f, 0.14f, 0.14f, 1.0f});

        tab_row->addChild(hsplit_btn);
        tab_row->addChild(vsplit_btn);
        if (g_split != SplitMode::Single) tab_row->addChild(unsplit_btn);
        // The window's own buttons go here.
        if (const float buttons = XApplication::titleButtonsWidth(); buttons > 0.0f)
            tab_row->addChild(std::make_shared<Spacer>(buttons, 0));
    };

    // ── Rebuild: pane area ────────────────────────────────────────────────────
    g_rebuild_panes = [=]() {
        pane_container->clearChildren();

        auto make_pane = [&](uint32_t session_id, const std::string& name) {
            auto col = std::make_shared<FlexColumn>(
                std::vector<std::shared_ptr<Widget>>{});
            col->setFlexGrow(1.0f);
            col->setGap(0.0f);
            col->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 1.0f});

            // Thin pane label bar: which of the two it is (one alone, its tab says)
            auto hdr = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{});
            hdr->setFixedSize(0.0f, 18.0f);
            hdr->setPadding(3.0f);
            hdr->setBackgroundColor(Color{0.08f, 0.08f, 0.10f, 1.0f});
            auto hdr_lbl = std::make_shared<TextWidget>(name, 10.0f);
            hdr_lbl->setColor(Color{0.55f, 0.55f, 0.55f, 1.0f});
            hdr->addChild(hdr_lbl);
            if (g_split != SplitMode::Single) col->addChild(hdr);

            // Terminal content
            auto term_w = getOrMakePaneWidget(session_id);
            // (Not in a scroll view: the screen is the pane's size, the scrollback the
            // emulator's, shown by the wheel and Shift+Page Up.)
            term_w->setFlexGrow(1.0f);
            col->addChild(term_w);
            return col;
        };

        if (g_split == SplitMode::Horizontal) {
            auto row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{});
            row->setFlexGrow(1.0f);
            row->setGap(0.0f);

            auto pane0 = make_pane(g_primary_id,   sessionName(g_primary_id));
            auto pane1 = make_pane(g_secondary_id, sessionName(g_secondary_id));
            pane0->setFlexGrow(g_split_ratio);
            pane1->setFlexGrow(1.0f - g_split_ratio);
            g_pane0_w = pane0;
            g_pane1_w = pane1;

            auto splitter = std::make_shared<SplitterWidget>(
                SplitterWidget::Orientation::Vertical);
            splitter->onDrag(moveDivider);
            row->addChild(pane0);
            row->addChild(splitter);
            row->addChild(pane1);
            pane_container->addChild(row);

        } else if (g_split == SplitMode::Vertical) {
            auto pane0 = make_pane(g_primary_id,   sessionName(g_primary_id));
            auto pane1 = make_pane(g_secondary_id, sessionName(g_secondary_id));
            pane0->setFlexGrow(g_split_ratio);
            pane1->setFlexGrow(1.0f - g_split_ratio);
            g_pane0_w = pane0;
            g_pane1_w = pane1;

            auto splitter = std::make_shared<SplitterWidget>(
                SplitterWidget::Orientation::Horizontal);
            splitter->onDrag(moveDivider);
            pane_container->addChild(pane0);
            pane_container->addChild(splitter);
            pane_container->addChild(pane1);

        } else {
            if (g_primary_id) {
                auto pane0 = make_pane(g_primary_id, sessionName(g_primary_id));
                pane_container->addChild(pane0);
            } else {
                // No session yet — placeholder
                auto lbl = std::make_shared<TextWidget>(
                    g_for_administrators ? fbx::xkit::tr("Terminal is for administrators of this computer. This account isn't one.")
                                         : fbx::xkit::tr("No sessions.  Press Ctrl+Shift+N or click \"+ New\"."), 13.0f);
                lbl->setColor(Color{0.35f, 0.35f, 0.35f, 1.0f});
                lbl->setPadding(30.0f);
                pane_container->addChild(lbl);
            }
        }
    };

    // ── Root layout ───────────────────────────────────────────────────────────
    auto root = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        tab_row,
        pane_container,
    });
    root->setGap(0.0f);
    root->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 1.0f});

    // Initial render with empty state
    g_rebuild_tabs();
    g_rebuild_panes();

    XApplication::setTitleBar(kTabBarHeight);
    XApplication::setOnResize([](int, int) { if (g_rebuild_tabs) g_rebuild_tabs(); });
    return XApplication::Run(root, "/tmp/freebsdx.sock", /*sandboxed=*/false,
                             /*is_shell=*/false,
        [=](XBusClient& xbus) {
            g_xbus = &xbus;
            XApplication::setTitle(fbx::xkit::tr("Terminal"));
            // (Anything else, or nothing saved: the standard. Chosen but not installed now: the
            // standard too, the choice kept for when it is again.)
            AppSettings::load("font", [](const std::string& v) {
                const bool mono = v == "x-hangul-mono", here = fbx::xrender::FontManager::hasXHangulMono();
                if (mono && !here) LOG_INFO("X Hangul Mono was chosen, but its files aren't here: the standard font.");
                setTermFont(mono && here, false);
            });
            g_rebuild_tabs();   // (now it's known whether the window's buttons are in it)

            // ── List existing sessions from TerminalService ────────────────────
            // (handles Terminal.xapp restart → reattach to live sessions)
            auto load_sessions_page = std::make_shared<std::function<void(uint32_t)>>();
            *load_sessions_page = [=, &xbus, &load_sessions_page](uint32_t page) {
                TerminalSessionIdRequest req{};
                req.session_id_ = page;  // page index in session_id field
                xbus.Call("com.freebsdx.Terminal",
                          static_cast<uint32_t>(TerminalOpcode::ListSessions),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                          [=, &load_sessions_page](const XBusMessage& resp) {
                    TerminalListPage lp{};
                    std::memcpy(&lp, resp.payload_, sizeof(lp));

                    for (uint32_t i = 0; i < lp.count_; ++i) {
                        const auto& e = lp.entries_[i];
                        if (e.id_ == 0) continue;
                        char name[sizeof(e.name_) + 1]{};
                        std::strncpy(name, e.name_, sizeof(e.name_));
                        // Avoid duplicates
                        bool found = false;
                        for (auto& s : g_sessions)
                            if (s.id == e.id_) { found = true; break; }
                        if (!found)
                            g_sessions.push_back({e.id_, name, false});
                    }

                    if (lp.has_more_) {
                        if (*load_sessions_page)
                            (*load_sessions_page)(lp.page_ + 1);
                    } else {
                        // All sessions loaded — attach to the most recent one
                        if (!g_sessions.empty() && script.empty()) {
                            g_primary_id = g_sessions.back().id;
                            attachSession(g_primary_id);
                        } else {
                            // No existing sessions — create a fresh one
                            createSession("", 80, 24,
                                [script](uint32_t id, const std::string& name) {
                                if (!id) return;
                                g_sessions.push_back({id, name, true});
                                g_primary_id = id;
                                if (!script.empty()) runScript(id, script);
                                if (g_rebuild_tabs)  g_rebuild_tabs();
                                if (g_rebuild_panes) g_rebuild_panes();
                            });
                            return;
                        }
                        if (g_rebuild_tabs)  g_rebuild_tabs();
                        if (g_rebuild_panes) g_rebuild_panes();
                    }
                });
            };
            (*load_sessions_page)(0);

            // ── Broadcast handler ──────────────────────────────────────────────
            xbus.OnBroadcast([=, &xbus](const XBusMessage& bcast) {
                if (std::strcmp(bcast.service_name_, "com.freebsdx.Terminal") != 0)
                    return;

                // OutputChunk → route to the matching TerminalWidget
                if (bcast.opcode_ ==
                    static_cast<uint32_t>(TerminalOpcode::OutputChunk))
                {
                    TerminalDataChunk chunk{};
                    std::memcpy(&chunk, bcast.payload_, sizeof(chunk));
                    uint32_t sid = chunk.session_id_;
                    auto it = g_pane_widgets.find(sid);
                    if (it != g_pane_widgets.end() && chunk.size_ > 0 &&
                        chunk.size_ <= sizeof(chunk.data_)) {
                        try {
                            it->second->appendOutput(chunk.data_,
                                                     static_cast<size_t>(chunk.size_));
                        } catch (...) {}
                    }
                    return;
                }

                // SessionChanged → refresh session list
                if (bcast.opcode_ ==
                    static_cast<uint32_t>(TerminalOpcode::SessionChanged))
                {
                    // A shell that has ended (`exit`, Ctrl+D): its tab closes, and
                    // with the last one the window.
                    TerminalSessionIdRequest ended{};
                    std::memcpy(&ended, bcast.payload_, sizeof(ended));
                    if (ended.session_id_ && sessionEnded(ended.session_id_)) return;
                    // Re-enumerate and sync g_sessions (add new, keep existing)
                    TerminalSessionIdRequest req{};
                    req.session_id_ = 0;
                    xbus.Call("com.freebsdx.Terminal",
                              static_cast<uint32_t>(TerminalOpcode::ListSessions),
                              {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                              [](const XBusMessage& resp) {
                        TerminalListPage lp{};
                        std::memcpy(&lp, resp.payload_, sizeof(lp));
                        for (uint32_t i = 0; i < lp.count_; ++i) {
                            const auto& e = lp.entries_[i];
                            if (!e.id_) continue;
                            bool found = false;
                            for (auto& s : g_sessions)
                                if (s.id == e.id_) {
                                    char name[sizeof(e.name_)+1]{};
                                    std::strncpy(name, e.name_, sizeof(e.name_));
                                    s.name = name;
                                    found = true; break;
                                }
                            if (!found) {
                                char name[sizeof(e.name_)+1]{};
                                std::strncpy(name, e.name_, sizeof(e.name_));
                                g_sessions.push_back({e.id_, name, false});
                            }
                        }
                        try {
                            if (g_rebuild_tabs) g_rebuild_tabs();
                        } catch (...) {}
                    });
                }
            });
        });
}

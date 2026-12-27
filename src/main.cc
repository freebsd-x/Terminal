// Terminal.xapp — tmux-style terminal multiplexer for FreeBSD-X
//
// Layout:
//   Tab bar, the window's title bar too: [session-1 ×] [session-2 ×] [+ New] ... [⊟ H] [⊞ V] [✕]
//   Pane area (flex): one or two TerminalWidget panes (H or V split)
//
// Features:
//   • Each visible pane is attached to a TerminalService session (PTY in compositor)
//   • Sessions survive Terminal.xapp closing: DetachSession keeps PTY alive
//   • On restart: ListSessions → reattach to existing sessions
//   • Tab bar: one tab per known session; click to focus primary pane
//   • Horizontal split (⊟): primary left, secondary right
//   • Vertical split (⊞): primary top, secondary bottom
//   • Ctrl+Shift+C/V: clipboard copy/paste (Ctrl+C and Ctrl+V stay the program's);
//     the right button's menu: Copy, Paste, Select all, Find
//   • Ctrl+Shift+F: find in the scrollback (Enter/Up older, Shift+Enter/Down newer)
//   • Ctrl+Shift+N: new session
//   • Ctrl+Shift+W: close / detach current pane session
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
#include "vt.h"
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
// The font of every pane: the standard monospace, or X Hangul Mono (the right button's menu;
// kept in the app's settings as "font": "x-hangul-mono" or "standard"). A change is counted,
// so each grid measures its cell again and lays its rows and columns out anew.
static bool                   g_x_hangul_mono = false;
static int                    g_font_changes  = 0;
static const char* termFontFamily() noexcept {
    return g_x_hangul_mono ? fbx::xrender::FontManager::kXHangulMono : "monospace";
}
static void setTermFont(bool x_hangul_mono, bool save) {
    if (x_hangul_mono != g_x_hangul_mono) {
        g_x_hangul_mono = x_hangul_mono;
        ++g_font_changes;
        XApplication::requestFrame();
    }
    if (save) AppSettings::save("font", x_hangul_mono ? "x-hangul-mono" : "standard");
}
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

[[maybe_unused]] static void destroySession(uint32_t id) {
    if (!g_xbus || !id) return;
    TerminalSessionIdRequest req{};
    req.session_id_ = id;
    g_xbus->Call("com.freebsdx.Terminal",
                 static_cast<uint32_t>(TerminalOpcode::DestroySession),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                 nullptr);
}

static void sendInput(uint32_t session_id, const char* data, size_t n) {
    if (!g_xbus || !session_id || n == 0) return;
    // Break into ≤248-byte chunks
    while (n > 0) {
        size_t chunk_sz = std::min(n, sizeof(TerminalDataChunk::data_));
        TerminalDataChunk chunk{};
        chunk.session_id_ = session_id;
        chunk.size_       = static_cast<uint32_t>(chunk_sz);
        std::memcpy(chunk.data_, data, chunk_sz);
        g_xbus->Call("com.freebsdx.Terminal",
                     static_cast<uint32_t>(TerminalOpcode::SendInput),
                     {reinterpret_cast<const uint8_t*>(&chunk), sizeof(chunk)},
                     nullptr);
        data += chunk_sz;
        n    -= chunk_sz;
    }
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

// ── TerminalWidget ────────────────────────────────────────────────────────────
// A session's screen: the emulator (vt.h) fed with its output, sending what's typed
// (and the emulator's answers) back as SendInput calls. The PTY is the service's.

class TerminalWidget : public Widget {
public:
    explicit TerminalWidget(uint32_t session_id) noexcept
        : session_id_(session_id), screen_(80, 24) {}

    uint32_t sessionId() const noexcept { return session_id_; }

    void appendOutput(const uint8_t* data, size_t n) noexcept {
        std::string replies, clip;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            screen_.feed(std::string_view(reinterpret_cast<const char*>(data), n));
            replies = screen_.takeReplies();
            clip = screen_.takeClipboard();
            // New output brings a scrolled-back view down to it.
            if (scroll_back_ != 0) scroll_back_ = 0;
        }
        // (The program asked: where's the cursor, what are you, what colour's the
        // background. Claude Code and the like wait for these before drawing.)
        if (!replies.empty()) sendInput(session_id_, replies.data(), replies.size());
        // A program copied (OSC 52: Claude Code's /copy, editors, tmux).
        if (!clip.empty())
            if (auto* bus = XApplication::getBus()) Clipboard::setString(*bus, clip);
        XApplication::requestFrame();
    }

    // What to copy: the selection; nothing if nothing's selected (it was the whole
    // screen, which a copy that missed its selection put on the clipboard instead).
    std::string getOutput() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!selection.on) return {};
        const auto [first, last] = selection.ordered();
        return screen_.textBetween(first.first, first.second, last.first, last.second);
    }

    void sendKey(char c) noexcept { sendInput(session_id_, &c, 1); }
    void sendSeq(const char* s, size_t n) noexcept { sendInput(session_id_, s, n); }
    void sendText(const std::string& s) noexcept { if (!s.empty()) sendInput(session_id_, s.data(), s.size()); }

    // Under the lock: the screen, to read or resize.
    template <typename F> auto withScreen(F&& f) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return f(screen_, scroll_back_);
    }
    template <typename F> auto withScreenMut(F&& f) {
        std::lock_guard<std::mutex> lock(mutex_);
        return f(screen_, scroll_back_);
    }

    [[nodiscard]] std::shared_ptr<Element> createElement() noexcept override;

private:
    uint32_t session_id_;
    mutable std::mutex mutex_;
    fbx::term::Screen screen_;
    int scroll_back_ = 0;   // lines of the scrollback shown above the screen

public:
    // What's selected, in the screen's absolute numbering (Screen::dropped()+index), so
    // it stays on its text as more scrolls in. a is where it began, b where it is.
    struct Selection {
        bool on = false;
        uint64_t a_row = 0, b_row = 0;
        int a_col = 0, b_col = 0;
        // Ordered: first (row, col) to last.
        [[nodiscard]] std::pair<std::pair<uint64_t, int>, std::pair<uint64_t, int>> ordered() const {
            auto a = std::make_pair(a_row, a_col), b = std::make_pair(b_row, b_col);
            return a <= b ? std::make_pair(a, b) : std::make_pair(b, a);
        }
    };
    Selection selection;
    std::string preedit;   // what the input method is composing
    // Ctrl+Shift+F: what's looked for, which match of how many (index -1: none), and
    // where the one shown starts, to go on from.
    struct Search {
        bool on = false;
        std::string query;
        int index = -1, total = 0;
        bool has_at = false;
        uint64_t at_row = 0;
        int at_col = 0;
    };
    Search search;
};

// The palette: xterm's 256 colours, the first 16 a little softer than VGA's.
static Color paletteColor(uint8_t i) {
    static const uint32_t kBase[16] = {
        0x1c1c1f, 0xe06c75, 0x98c379, 0xe5c07b, 0x61afef, 0xc678dd, 0x56b6c2, 0xd0d0d0,
        0x5c6370, 0xff7b86, 0xb5e890, 0xffd68a, 0x80c4ff, 0xe09cf2, 0x76d6e2, 0xffffff,
    };
    uint32_t rgb;
    if (i < 16) {
        rgb = kBase[i];
    } else if (i < 232) {
        const int k = i - 16;
        const auto level = [](int v) { return v == 0 ? 0 : 55 + v * 40; };
        rgb = (static_cast<uint32_t>(level(k / 36)) << 16) | (static_cast<uint32_t>(level(k / 6 % 6)) << 8) | static_cast<uint32_t>(level(k % 6));
    } else {
        const uint32_t g = 8 + (i - 232) * 10;
        rgb = (g << 16) | (g << 8) | g;
    }
    return Color{((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f, 1.0f};
}

static constexpr Color kDefaultFg{0.902f, 0.902f, 0.902f, 1.0f};   // (what OSC 10 answers)
static constexpr Color kDefaultBg{0.078f, 0.078f, 0.090f, 1.0f};   // (and OSC 11)
static constexpr Color kSelection{0.26f, 0.42f, 0.70f, 0.55f};
static constexpr Color kPreeditBg{0.22f, 0.24f, 0.30f, 1.0f};

static Color resolve(const fbx::term::Color& c, bool fg) {
    using K = fbx::term::Color::Kind;
    if (c.kind == K::Indexed) return paletteColor(c.index);
    if (c.kind == K::Rgb) return Color{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, 1.0f};
    return fg ? kDefaultFg : kDefaultBg;
}

// A screen line's text, for what reads the screen (accessibility, UI tests): it draws
// nothing, the grid does.
class RenderTermRowText : public RenderNode {
public:
    void setText(std::string t) noexcept { text_ = std::move(t); }
    [[nodiscard]] std::string visibleText() const override { return text_; }
    [[nodiscard]] Size performLayout(const Constraints& c) noexcept override { return c.clamp({0, 0}); }
    void paintSelf(fbx::xrender::DisplayList&, Offset) noexcept override {}

private:
    std::string text_;
};

// The terminal drawn as a grid of cells: each run of one style as one piece of text
// at its column (ASCII in the monospace face lines up by itself; anything else goes
// a character at a time, at its own cell, so wide ones take exactly two).
class RenderTermGrid : public RenderNode {
public:
    static constexpr float kFontSize = 13.0f;
    static constexpr float kLineH    = 17.0f;
    static constexpr float kPad      = 6.0f;

    // Where the cursor's cell is in the window.
    [[nodiscard]] Offset cursorAt() const noexcept {
        const Offset o = getAbsoluteOffset();
        return {o.x_ + kPad + static_cast<float>(snap_.cursor_col) * cellWidth(), o.y_ + kPad + static_cast<float>(snap_.cursor_row) * kLineH};
    }

    struct Snapshot {
        std::vector<fbx::term::Line> lines;
        int cursor_row = 0, cursor_col = 0;
        bool cursor_visible = true;
        // The selection in shown rows (inclusive; none if !selection), and what the
        // input method is composing at the cursor.
        bool selection = false;
        int sel_r0 = 0, sel_c0 = 0, sel_r1 = 0, sel_c1 = 0;
        std::string preedit;
        std::string find_bar;   // "Find: …  2/5", top right, while finding
    };
    [[nodiscard]] bool selected(int r, int c) const {
        if (!snap_.selection) return false;
        if (r < snap_.sel_r0 || r > snap_.sel_r1) return false;
        if (r == snap_.sel_r0 && c < snap_.sel_c0) return false;
        if (r == snap_.sel_r1 && c > snap_.sel_c1) return false;
        return true;
    }

    void setSnapshot(Snapshot s) noexcept {
        snap_ = std::move(s);
        // A text node for each line, for whatever reads the screen.
        while (children().size() < snap_.lines.size()) addChild(std::make_shared<RenderTermRowText>());
        while (children_.size() > snap_.lines.size()) children_.pop_back();
        for (size_t r = 0; r < snap_.lines.size(); ++r) {
            std::string t;
            for (const fbx::term::Cell& c : snap_.lines[r])
                if (c.width != 0) appendUtf8(t, c.ch);
            while (!t.empty() && t.back() == ' ') t.pop_back();
            auto row = std::static_pointer_cast<RenderTermRowText>(children()[r]);
            row->setText(std::move(t));
            row->setOffset({kPad, kPad + static_cast<float>(r) * kLineH});
        }
    }
    [[nodiscard]] float cellWidth() const noexcept {
        if (cell_font_ != g_font_changes) {   // (the font was changed: its cell, once)
            cell_font_ = g_font_changes;
            cell_w_ = 0;
        }
        if (cell_w_ <= 0) cell_w_ = std::max(1.0f, fbx::xrender::FontManager::measureText("MMMMMMMMMM", kFontSize, termFontFamily(),
                                                                                             fbx::xrender::FontWeight::Regular,
                                                                                             fbx::xrender::FontStyle::Normal) / 10.0f);
        return cell_w_;
    }
    // How many columns and rows fit, as last laid out.
    [[nodiscard]] int fitCols() const noexcept { return fit_cols_; }
    [[nodiscard]] int fitRows() const noexcept { return fit_rows_; }

    [[nodiscard]] Size performLayout(const Constraints& c) noexcept override {
        // (A flex parent gives the space it grew it to as the minimum, the maximum
        // unbounded: that minimum, then.)
        const float w = c.max_width_ < 50000.0f ? c.max_width_ : std::max(c.min_width_, 800.0f);
        const float h = c.max_height_ < 50000.0f ? c.max_height_ : std::max(c.min_height_, 400.0f);
        fit_cols_ = std::max(2, static_cast<int>((w - kPad * 2) / cellWidth()));
        fit_rows_ = std::max(2, static_cast<int>((h - kPad * 2) / kLineH));
        for (const auto& child : children()) (void)child->layout({0, 0, 0, 0});
        return c.clamp({w, h});
    }

    void paintSelf(fbx::xrender::DisplayList& dl, Offset at) noexcept override {
        rect(dl, at.x_, at.y_, size_.width_, size_.height_, kDefaultBg);
        const float cw = cellWidth();
        for (size_t r = 0; r < snap_.lines.size(); ++r) {
            const fbx::term::Line& line = snap_.lines[r];
            const float y = at.y_ + kPad + static_cast<float>(r) * kLineH;
            const auto cellX = [&](size_t col) { return at.x_ + kPad + static_cast<float>(col) * cw; };
            // Backgrounds, a run of one colour at a time.
            for (size_t col = 0; col < line.size();) {
                const Color bg = cellColors(line[col], static_cast<int>(r), static_cast<int>(col)).second;
                size_t end = col + 1;
                while (end < line.size() && sameColor(cellColors(line[end], static_cast<int>(r), static_cast<int>(end)).second, bg)) ++end;
                if (!sameColor(bg, kDefaultBg)) rect(dl, cellX(col), y, cw * static_cast<float>(end - col), kLineH, bg);
                col = end;
            }
            // The selection, over the backgrounds and under the text.
            for (size_t col = 0; col < line.size(); ++col)
                if (selected(static_cast<int>(r), static_cast<int>(col))) rect(dl, cellX(col), y, cw, kLineH, kSelection);
            // Text: runs of plain cells of one style, wide or other characters alone.
            for (size_t col = 0; col < line.size();) {
                const fbx::term::Cell& cell = line[col];
                if (cell.width == 0 || cell.ch == U' ' || (cell.style.attrs & fbx::term::kHidden)) { ++col; continue; }
                const bool ascii = cell.ch < 0x80 && cell.width == 1;
                std::string text;
                size_t end = col;
                if (ascii) {
                    while (end < line.size() && line[end].width == 1 && line[end].ch < 0x80 && line[end].style == cell.style && line[end].link == cell.link &&
                           !cursorAt(static_cast<int>(r), static_cast<int>(end)) && !(cursorAt(static_cast<int>(r), static_cast<int>(col)) && end > col)) {
                        text += static_cast<char>(line[end].ch);
                        ++end;
                    }
                } else {
                    appendUtf8(text, cell.ch);
                    end = col + cell.width;
                }
                const Color fg = cellColors(cell, static_cast<int>(r), static_cast<int>(col)).first;
                // Box drawing and block elements, drawn to the cell's edges so they join
                // up across cells and rows (a font's glyphs leave gaps: Claude Code's
                // input box, its banner's pixel art).
                if (!ascii && drawShape(dl, cellX(col), y, cw, kLineH, cell.ch, fg)) {
                    col = std::max(end, col + 1);
                    continue;
                }
                textAt(dl, cellX(col), y + (kLineH - kFontSize) / 2 - 1, text, fg, cell.style.attrs);
                if (cell.style.attrs & fbx::term::kUnderline) rect(dl, cellX(col), y + kLineH - 3, cw * static_cast<float>(end - col), 1, fg);
                if (cell.style.attrs & fbx::term::kStrike) rect(dl, cellX(col), y + kLineH / 2, cw * static_cast<float>(end - col), 1, fg);
                if (cell.link && !(cell.style.attrs & fbx::term::kUnderline))   // (Ctrl+click opens it)
                    rect(dl, cellX(col), y + kLineH - 3, cw * static_cast<float>(end - col), 1, Color{fg.r, fg.g, fg.b, fg.a * 0.45f});
                col = std::max(end, col + 1);
            }
        }
        // What the input method is composing (a Hangul syllable on its way): at the
        // cursor, on its own background, underlined, over what's there.
        if (!snap_.preedit.empty() && snap_.cursor_row < static_cast<int>(snap_.lines.size())) {
            const int cells = utf8Cells(snap_.preedit);
            const float px = at.x_ + kPad + static_cast<float>(snap_.cursor_col) * cw;
            const float py = at.y_ + kPad + static_cast<float>(snap_.cursor_row) * kLineH;
            rect(dl, px, py, cw * static_cast<float>(cells), kLineH, kPreeditBg);
            textAt(dl, px, py + (kLineH - kFontSize) / 2 - 1, snap_.preedit, kDefaultFg, 0);
            rect(dl, px, py + kLineH - 2, cw * static_cast<float>(cells), 1, kDefaultFg);
        }
        // Finding: what's looked for and which match, in a box at the top right.
        if (!snap_.find_bar.empty()) {
            const float w = cw * static_cast<float>(utf8Cells(snap_.find_bar)) + 16, h = kLineH + 8;
            const float x = at.x_ + size_.width_ - w - 10, y = at.y_ + 6;
            rect(dl, x - 1, y - 1, w + 2, h + 2, Color{0.36f, 0.46f, 0.66f, 1.0f});
            rect(dl, x, y, w, h, Color{0.13f, 0.14f, 0.17f, 1.0f});
            textAt(dl, x + 8, y + 4 + (kLineH - kFontSize) / 2 - 1, snap_.find_bar, kDefaultFg, 0);
        }
    }
    // How many cells some UTF-8 text takes.
    static int utf8Cells(const std::string& s) {
        int cells = 0;
        for (size_t i = 0; i < s.size();) {
            const unsigned char b = static_cast<unsigned char>(s[i]);
            const size_t len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
            char32_t c = len == 1 ? b : len == 2 ? (b & 0x1F) : len == 3 ? (b & 0x0F) : (b & 0x07);
            for (size_t k = 1; k < len && i + k < s.size(); ++k) c = (c << 6) | (s[i + k] & 0x3F);
            cells += std::max(1, fbx::term::charWidth(c));
            i += len;
        }
        return cells;
    }
    // Where a window point falls in the grid: the shown row and column, clamped.
    [[nodiscard]] std::pair<int, int> cellAt(float x, float y) const noexcept {
        const Offset o = getAbsoluteOffset();
        const int col = static_cast<int>(std::floor((x - o.x_ - kPad) / cellWidth()));
        const int row = static_cast<int>(std::floor((y - o.y_ - kPad) / kLineH));
        return {std::clamp(row, 0, std::max(0, fit_rows_ - 1)), std::clamp(col, 0, std::max(0, fit_cols_ - 1))};
    }

private:
    bool cursorAt(int r, int c) const { return snap_.cursor_visible && r == snap_.cursor_row && c == snap_.cursor_col; }
    // A cell's colours, inverse and the cursor (a block) taken in.
    std::pair<Color, Color> cellColors(const fbx::term::Cell& cell, int r, int c) const {
        Color fg = resolve(cell.style.fg, true), bg = resolve(cell.style.bg, false);
        // Bold with one of the first 8 colours brightens it, as xterm does.
        if ((cell.style.attrs & fbx::term::kBold) && cell.style.fg.kind == fbx::term::Color::Indexed && cell.style.fg.index < 8)
            fg = paletteColor(cell.style.fg.index + 8);
        if (cell.style.attrs & fbx::term::kInverse) std::swap(fg, bg);
        if (cell.style.attrs & fbx::term::kDim) fg.a = 0.6f;
        const bool cursor = cursorAt(r, c) || (cell.width == 0 && c > 0 && cursorAt(r, c - 1));
        if (cursor) {
            Color block = fg;
            block.a = 1.0f;
            return {bg.a > 0 ? Color{bg.r, bg.g, bg.b, 1.0f} : kDefaultBg, block};
        }
        return {fg, bg};
    }
    // A box-drawing or block character drawn as rectangles in its cell; false for others.
    static bool drawShape(fbx::xrender::DisplayList& dl, float x, float y, float w, float h, char32_t ch, const Color& fg) {
        if (ch >= 0x2580 && ch <= 0x259F) {
            const auto fill = [&](float fx, float fy, float fw, float fh, float alpha = 1.0f) {
                Color c = fg;
                c.a *= alpha;
                rect(dl, x + fx * w, y + fy * h, fw * w, fh * h, c);
            };
            switch (ch) {
                case 0x2580: fill(0, 0, 1, 0.5f); return true;
                case 0x2588: fill(0, 0, 1, 1); return true;
                case 0x2590: fill(0.5f, 0, 0.5f, 1); return true;
                case 0x2591: fill(0, 0, 1, 1, 0.25f); return true;
                case 0x2592: fill(0, 0, 1, 1, 0.5f); return true;
                case 0x2593: fill(0, 0, 1, 1, 0.75f); return true;
                case 0x2594: fill(0, 0, 1, 0.125f); return true;
                case 0x2595: fill(0.875f, 0, 0.125f, 1); return true;
                default: break;
            }
            if (ch >= 0x2581 && ch <= 0x2587) {   // lower 1/8 .. 7/8
                const float k = static_cast<float>(ch - 0x2580) / 8.0f;
                fill(0, 1 - k, 1, k);
                return true;
            }
            if (ch >= 0x2589 && ch <= 0x258F) {   // left 7/8 .. 1/8
                const float k = static_cast<float>(0x2590 - ch) / 8.0f;
                fill(0, 0, k, 1);
                return true;
            }
            // Quadrants: upper-left 1, upper-right 2, lower-left 4, lower-right 8.
            static const uint8_t kQuads[] = {4, 8, 1, 1 | 4 | 8, 1 | 8, 1 | 2 | 4, 1 | 2 | 8, 2, 2 | 4, 2 | 4 | 8};
            const uint8_t q = kQuads[ch - 0x2596];
            if (q & 1) fill(0, 0, 0.5f, 0.5f);
            if (q & 2) fill(0.5f, 0, 0.5f, 0.5f);
            if (q & 4) fill(0, 0.5f, 0.5f, 0.5f);
            if (q & 8) fill(0.5f, 0.5f, 0.5f, 0.5f);
            return true;
        }
        if (ch < 0x2500 || ch > 0x257F) return false;
        // Arms from the middle to the edges: up, down, left, right; 1 light, 2 heavy,
        // 3 double.
        struct Arms { char16_t ch; uint8_t up, down, left, right; };
        static const Arms kArms[] = {
            {0x2500, 0, 0, 1, 1}, {0x2501, 0, 0, 2, 2}, {0x2502, 1, 1, 0, 0}, {0x2503, 2, 2, 0, 0},
            {0x250C, 0, 1, 0, 1}, {0x250F, 0, 2, 0, 2}, {0x2510, 0, 1, 1, 0}, {0x2513, 0, 2, 2, 0},
            {0x2514, 1, 0, 0, 1}, {0x2517, 2, 0, 0, 2}, {0x2518, 1, 0, 1, 0}, {0x251B, 2, 0, 2, 0},
            {0x251C, 1, 1, 0, 1}, {0x2523, 2, 2, 0, 2}, {0x2524, 1, 1, 1, 0}, {0x252B, 2, 2, 2, 0},
            {0x252C, 0, 1, 1, 1}, {0x2533, 0, 2, 2, 2}, {0x2534, 1, 0, 1, 1}, {0x253B, 2, 0, 2, 2},
            {0x253C, 1, 1, 1, 1}, {0x254B, 2, 2, 2, 2},
            {0x2550, 0, 0, 3, 3}, {0x2551, 3, 3, 0, 0}, {0x2554, 0, 3, 0, 3}, {0x2557, 0, 3, 3, 0},
            {0x255A, 3, 0, 0, 3}, {0x255D, 3, 0, 3, 0}, {0x2560, 3, 3, 0, 3}, {0x2563, 3, 3, 3, 0},
            {0x2566, 0, 3, 3, 3}, {0x2569, 3, 0, 3, 3}, {0x256C, 3, 3, 3, 3},
            {0x256D, 0, 1, 0, 1}, {0x256E, 0, 1, 1, 0}, {0x256F, 1, 0, 1, 0}, {0x2570, 1, 0, 0, 1},
            {0x2574, 0, 0, 1, 0}, {0x2575, 1, 0, 0, 0}, {0x2576, 0, 0, 0, 1}, {0x2577, 0, 1, 0, 0},
            {0x2578, 0, 0, 2, 0}, {0x2579, 2, 0, 0, 0}, {0x257A, 0, 0, 0, 2}, {0x257B, 0, 2, 0, 0},
        };
        const Arms* a = nullptr;
        for (const Arms& e : kArms)
            if (e.ch == ch) a = &e;
        if (!a) return false;   // (dashed lines and the rest: the font's)
        const float t1 = std::max(1.0f, std::round(w / 8.0f)), t2 = t1 * 2;
        const float cx = std::floor(x + w / 2), cy = std::floor(y + h / 2);
        const auto thick = [&](uint8_t k) { return k == 2 ? t2 : t1; };
        // Each arm reaches the middle and overlaps the crossing one, so corners close.
        const auto vertical = [&](uint8_t k, float y0, float y1) {
            if (!k) return;
            if (k == 3) {
                rect(dl, cx - t1 - t1 / 2, y0, t1, y1 - y0, fg);
                rect(dl, cx + t1 / 2, y0, t1, y1 - y0, fg);
            } else {
                rect(dl, cx - thick(k) / 2, y0, thick(k), y1 - y0, fg);
            }
        };
        const auto horizontal = [&](uint8_t k, float x0, float x1) {
            if (!k) return;
            if (k == 3) {
                rect(dl, x0, cy - t1 - t1 / 2, x1 - x0, t1, fg);
                rect(dl, x0, cy + t1 / 2, x1 - x0, t1, fg);
            } else {
                rect(dl, x0, cy - thick(k) / 2, x1 - x0, thick(k), fg);
            }
        };
        const float reach_v = std::max(thick(a->left), thick(a->right)) / 2 + (a->left == 3 || a->right == 3 ? t1 : 0);
        const float reach_h = std::max(thick(a->up), thick(a->down)) / 2 + (a->up == 3 || a->down == 3 ? t1 : 0);
        vertical(a->up, y, cy + (a->left || a->right ? reach_v : 0));
        vertical(a->down, cy - (a->left || a->right ? reach_v : 0), y + h);
        horizontal(a->left, x, cx + (a->up || a->down ? reach_h : 0));
        horizontal(a->right, cx - (a->up || a->down ? reach_h : 0), x + w);
        return true;
    }
    static bool sameColor(const Color& a, const Color& b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; }
    static void rect(fbx::xrender::DisplayList& dl, float x, float y, float w, float h, const Color& c) {
        fbx::shared::RectData d{.x_ = x, .y_ = y, .width_ = w, .height_ = h, .r_ = c.r, .g_ = c.g, .b_ = c.b, .a_ = c.a,
                                .border_radius_ = 0, .shadow_blur_ = 0, .shadow_alpha_ = 0};
        dl.addCommand(fbx::shared::CommandType::DrawRect, {reinterpret_cast<const uint8_t*>(&d), sizeof(d)});
    }
    static void textAt(fbx::xrender::DisplayList& dl, float x, float y, const std::string& text, const Color& c, uint16_t attrs) {
        fbx::shared::TextData td{};
        td.x_ = x;
        td.y_ = y;
        td.font_size_ = kFontSize;
        td.r_ = c.r; td.g_ = c.g; td.b_ = c.b; td.a_ = c.a;
        td.string_length_ = static_cast<uint32_t>(text.size());
        td.font_weight_ = (attrs & fbx::term::kBold) ? 700 : 400;
        td.font_style_ = (attrs & fbx::term::kItalic) ? 1 : 0;
        std::snprintf(td.font_family_, sizeof(td.font_family_), "%s", termFontFamily());
        std::vector<uint8_t> payload(sizeof(td) + text.size());
        std::memcpy(payload.data(), &td, sizeof(td));
        std::memcpy(payload.data() + sizeof(td), text.data(), text.size());
        dl.addCommand(fbx::shared::CommandType::DrawText, payload);
    }
    static void appendUtf8(std::string& out, char32_t c) {
        if (c < 0x80) { out += static_cast<char>(c); return; }
        if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); return; }
        if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        }
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }

    Snapshot snap_;
    mutable float cell_w_ = 0;
    mutable int cell_font_ = 0;   // g_font_changes when it was measured
    int fit_cols_ = 80, fit_rows_ = 24;
};

// What a key sends, as xterm does: cursor keys by the application-cursor mode, with
// modifiers as ";m" (1 + Shift 1, Alt 2, Ctrl 4), function keys, Ctrl and Alt on
// characters. Empty for keys it doesn't know.
static std::string keyBytes(int key, int32_t ch, uint32_t mods, bool app_cursor) {
    const bool shift = mods & 1, ctrl = mods & 2, alt = mods & 4;
    const int m = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);
    const auto cursor = [&](char final) -> std::string {
        if (m > 1) return std::string("\x1b[1;") + std::to_string(m) + final;
        return std::string(app_cursor ? "\x1bO" : "\x1b[") + final;
    };
    const auto tilde = [&](int n) -> std::string {
        return "\x1b[" + std::to_string(n) + (m > 1 ? ";" + std::to_string(m) : std::string()) + "~";
    };
    switch (key) {
        case 103: return cursor('A');
        case 108: return cursor('B');
        case 106: return cursor('C');
        case 105: return cursor('D');
        case 102: return cursor('H');
        case 107: return cursor('F');
        case 110: return tilde(2);    // Insert
        case 111: return tilde(3);    // Delete
        case 104: return tilde(5);    // Page Up
        case 109: return tilde(6);    // Page Down
        case 59: return m > 1 ? "\x1b[1;" + std::to_string(m) + "P" : "\x1bOP";   // F1-F4
        case 60: return m > 1 ? "\x1b[1;" + std::to_string(m) + "Q" : "\x1bOQ";
        case 61: return m > 1 ? "\x1b[1;" + std::to_string(m) + "R" : "\x1bOR";
        case 62: return m > 1 ? "\x1b[1;" + std::to_string(m) + "S" : "\x1bOS";
        case 63: return tilde(15);
        case 64: return tilde(17);
        case 65: return tilde(18);
        case 66: return tilde(19);
        case 67: return tilde(20);
        case 68: return tilde(21);
        case 87: return tilde(23);
        case 88: return tilde(24);
        case 1: return alt ? "\x1b\x1b" : "\x1b";
        case 14: return ctrl ? "\x08" : alt ? "\x1b\x7f" : "\x7f";            // Backspace
        case 15: return shift ? "\x1b[Z" : "\t";                              // Tab
        // Enter; with Shift or Alt it's Meta-Enter, a new line in Claude Code's prompt
        // (and most line editors) rather than sending it.
        case 28: case 96: return (shift || alt) ? "\x1b\r" : "\r";
        default: break;
    }
    if (ch <= 0) return {};
    std::string out;
    if (ctrl) {
        // Ctrl with a letter or one of @[\]^_ (and space): the C0 control.
        char32_t c = static_cast<char32_t>(ch);
        if (c >= 'a' && c <= 'z') c -= 32;
        if ((c >= '@' && c <= '_') || c == ' ' || c == '?') {
            const char b = c == ' ' ? 0 : c == '?' ? 0x7f : static_cast<char>(c & 0x1f);
            if (alt) out += '\x1b';
            out += b;
            return out;
        }
    }
    if (alt) out += '\x1b';
    const char32_t c = static_cast<char32_t>(ch);
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { out += static_cast<char>(0xE0 | (c >> 12)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    else { out += static_cast<char>(0xF0 | (c >> 18)); out += static_cast<char>(0x80 | ((c >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    return out;
}

// Pasted text as a program wants it: newlines as Enter (\r), and inside the
// bracketed-paste markers when it asked for them (so a paste isn't run line by line;
// an end marker inside the text is taken out, or it could end the paste early).
static std::string pasteBytes(std::string text, bool bracketed) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
        out += text[i] == '\n' ? '\r' : text[i];
    }
    if (!bracketed) return out;
    for (size_t at; (at = out.find("\x1b[201~")) != std::string::npos;) out.erase(at, 6);
    return "\x1b[200~" + out + "\x1b[201~";
}

class TerminalElement : public Element {
public:
    explicit TerminalElement(std::shared_ptr<TerminalWidget> widget)
    {
        widget_ = std::move(widget);
        grid_ = std::make_shared<RenderTermGrid>();
        // The terminal grid is an editable text surface — show the I-beam.
        grid_->setCursor(CursorShape::Text);
        // Dark in the light theme too: programs pick their colours for that.
        grid_->setKeepColors(true);
        renderNode_ = std::static_pointer_cast<RenderNode>(grid_);
    }

    void mount(std::shared_ptr<Element> parent) noexcept override {
        parent_ = parent;
        renderNode_->setOwnerElement(shared_from_this());
        // The primary pane takes the keyboard: a terminal is for typing into,
        // and only a click on it used to give it focus.
        auto term = std::static_pointer_cast<TerminalWidget>(widget_);
        if (term->sessionId() == g_primary_id) {
            XApplication::requestFocus(shared_from_this());
            activateIme();
        }
    }
    void update(std::shared_ptr<Widget> newWidget) noexcept override {
        widget_ = newWidget;
    }
    // Tab belongs to the shell (completion); Shift+Tab still leaves the pane.
    [[nodiscard]] bool wantsTabKey() const noexcept override { return true; }
    void unmount() noexcept override {
        deactivateIme();
        parent_.reset();
    }

    void syncState() noexcept override {
        Element::syncState();
        auto term = std::static_pointer_cast<TerminalWidget>(widget_);
        grid_->setFlexGrow(term->flexGrow());   // (it fills the pane, below the label)
        // The pane's size, as last laid out, is the screen's (and the PTY's).
        const int cols = grid_->fitCols(), rows = grid_->fitRows();
        const bool resized = term->withScreenMut([&](fbx::term::Screen& s, int&) {
            if (s.cols() == cols && s.rows() == rows) return false;
            s.resize(cols, rows);
            return true;
        });
        if (resized) term->selection.on = false;   // (its rows were the old ones)
        if (resized && g_xbus && term->sessionId()) {
            TerminalResizeRequest req{};
            req.session_id_ = term->sessionId();
            req.cols_ = static_cast<uint16_t>(cols);
            req.rows_ = static_cast<uint16_t>(rows);
            g_xbus->Call("com.freebsdx.Terminal", static_cast<uint32_t>(TerminalOpcode::ResizeSession),
                         {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, nullptr);
        }
        RenderTermGrid::Snapshot snap = term->withScreen([](const fbx::term::Screen& s, int back) {
            RenderTermGrid::Snapshot out;
            const auto& history = s.scrollback();
            back = std::min<int>(back, static_cast<int>(history.size()));
            for (int i = static_cast<int>(history.size()) - back; i < static_cast<int>(history.size()); ++i)
                out.lines.push_back(history[static_cast<size_t>(i)]);
            for (int r = 0; r < s.rows() && static_cast<int>(out.lines.size()) < s.rows(); ++r) out.lines.push_back(s.line(r));
            out.cursor_row = s.cursorRow() + back;
            out.cursor_col = s.cursorCol();
            out.cursor_visible = s.cursorVisible() && back == 0;
            return out;
        });
        // The selection, in shown rows: the first shown row's absolute number is
        // dropped + scrollback - back.
        term->withScreen([&](const fbx::term::Screen& s, int back) {
            const auto& sel = term->selection;
            if (!sel.on) return 0;
            const int64_t top = static_cast<int64_t>(s.dropped()) + static_cast<int64_t>(s.altScreen() ? 0 : s.scrollback().size()) - back;
            const auto [first, last] = sel.ordered();
            const int64_t r0 = static_cast<int64_t>(first.first) - top, r1 = static_cast<int64_t>(last.first) - top;
            if (r1 < 0 || r0 >= static_cast<int64_t>(snap.lines.size())) return 0;
            snap.selection = true;
            snap.sel_r0 = static_cast<int>(std::max<int64_t>(r0, 0));
            snap.sel_c0 = r0 < 0 ? 0 : first.second;
            snap.sel_r1 = static_cast<int>(std::min<int64_t>(r1, static_cast<int64_t>(snap.lines.size()) - 1));
            snap.sel_c1 = r1 >= static_cast<int64_t>(snap.lines.size()) ? s.cols() - 1 : last.second;
            return 0;
        });
        snap.preedit = term->search.on ? std::string() : term->preedit;
        if (term->search.on) {
            const auto& f = term->search;
            snap.find_bar = fbx::xkit::tr("Find:") + " " + f.query;
            if (!f.query.empty())
                snap.find_bar += f.total ? "   " + std::to_string(f.index + 1) + "/" + std::to_string(f.total) : "   " + fbx::xkit::tr("no matches");
        }
        grid_->setSnapshot(std::move(snap));
    }

    [[nodiscard]] bool handleEvent(const InputMessage& ev) noexcept override {
        auto term = std::static_pointer_cast<TerminalWidget>(widget_);

        // The input method asks where the cursor is. What's before it is the program's, not
        // ours to replace: only the syllable being composed can turn into Hanja.
        if (ev.type_ == InputEventType::ImeQuery) {
            if (auto* bus = XApplication::getBus()) {
                const Offset at = grid_->cursorAt();
                IMEContext c{};
                c.query_ = static_cast<uint32_t>(ev.value_a_);
                c.x_ = at.x_; c.y_ = at.y_; c.height_ = RenderTermGrid::kLineH;
                bus->Call("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Context),
                          {reinterpret_cast<const uint8_t*>(&c), sizeof(c)}, [](const XBusMessage&) {});
            }
            return true;
        }
        // The input method: finished text goes to the program, what's being composed
        // is shown at the cursor till then.
        if (ev.type_ == InputEventType::ImePreedit || ev.type_ == InputEventType::ImeCommit) {
            if (!ime_text_.take(ev)) return true;   // (more of it follows)
            const std::string& text = ime_text_.text();
            if (ev.type_ == InputEventType::ImePreedit) {
                term->preedit = text;
            } else {
                term->preedit.clear();
                if (term->search.on) {
                    term->search.query += text;
                    runSearch(*term, 0);
                } else {
                    clearSelection(*term);
                    term->sendText(text);
                }
            }
            XApplication::requestFrame();
            return true;
        }

        if (ev.type_ == InputEventType::MouseButton || ev.type_ == InputEventType::MouseMove) {
            float mx = 0, my = 0;
            XApplication::cursorPosition(mx, my);
            const auto [row, col] = grid_->cellAt(mx, my);
            const bool down = ev.type_ == InputEventType::MouseButton && ev.char_value_ != 0;
            const bool up = ev.type_ == InputEventType::MouseButton && ev.char_value_ == 0;
            const uint32_t button = ev.type_ == InputEventType::MouseButton ? (ev.modifiers_ >> 16) : 0;
            const bool shift = (ev.modifiers_ & 1) != 0;
            const bool captured = XApplication::getPointerCapture().get() == this;
            if (ev.type_ == InputEventType::MouseMove && !captured && !reporting_drag_) return Element::handleEvent(ev);
            if (down) {
                XApplication::requestFocus(shared_from_this());
                activateIme();
            }
            // Ctrl+click on a link (OSC 8) or a web address in the text: opened.
            if (down && (ev.modifiers_ & 2) && (button == 272 || button == 0)) {
                const std::string url = term->withScreen([&](const fbx::term::Screen& s, int back) {
                    return urlAt(s, absoluteRow(s, back, row), col);
                });
                if (!url.empty()) {
                    openUrl(url);
                    return true;
                }
            }
            // A program that asked for the mouse (and not Shift held) gets it.
            const int mode = term->withScreen([](const fbx::term::Screen& s, int back) { return back == 0 ? s.mouseMode() : 0; });
            if (mode && !shift && !selecting_) {
                const int b = button == 273 ? 2 : button == 274 ? 1 : 0;
                if (down) {
                    reporting_drag_ = true;
                    reportMouse(*term, b, row, col, true, false);
                    XApplication::capturePointer(shared_from_this());
                } else if (up) {
                    reporting_drag_ = false;
                    reportMouse(*term, b, row, col, false, false);
                } else if (mode >= 1002) {
                    reportMouse(*term, b, row, col, true, true);
                }
                return true;
            }
            if (down && button == 274) {   // middle: paste
                pasteClipboard(term);
                return true;
            }
            if (down && button == 273) {   // right: Copy, Paste, Select all, Find (as Windows Terminal)
                showMenu(term, mx, my);
                return true;
            }
            if (down && (button == 272 || button == 0)) {
                const auto now = std::chrono::steady_clock::now();
                const bool again = now - last_click_ < std::chrono::milliseconds(400) && row == last_row_ && col == last_col_;
                clicks_ = again ? clicks_ % 3 + 1 : 1;
                last_click_ = now;
                last_row_ = row;
                last_col_ = col;
                term->withScreen([&](const fbx::term::Screen& s, int back) {
                    const uint64_t abs = absoluteRow(s, back, row);
                    auto& sel = term->selection;
                    sel.a_row = sel.b_row = abs;
                    sel.a_col = sel.b_col = col;
                    sel.on = false;
                    if (clicks_ >= 2) {
                        const auto [from, to] = unitAt(s, abs, col);
                        anchor_row_ = anchor_end_row_ = abs;
                        anchor_from_ = from;
                        anchor_to_ = to;
                        if (clicks_ >= 3) {   // the program's whole line, over its wraps
                            anchor_row_ = lineStart(s, abs);
                            anchor_end_row_ = lineEnd(s, abs);
                        }
                        sel.a_row = anchor_row_;
                        sel.b_row = anchor_end_row_;
                        sel.a_col = from;
                        sel.b_col = to;
                        sel.on = true;
                    }
                    return 0;
                });
                selecting_ = true;
                XApplication::capturePointer(shared_from_this());
                XApplication::requestFrame();
                return true;
            }
            if (selecting_ && (ev.type_ == InputEventType::MouseMove || up)) {
                term->withScreen([&](const fbx::term::Screen& s, int back) {
                    auto& sel = term->selection;
                    const uint64_t abs = absoluteRow(s, back, row);
                    if (clicks_ == 1) {
                        if (abs != sel.a_row || col != sel.a_col) sel.on = true;
                        sel.b_row = abs;
                        sel.b_col = col;
                    } else {
                        // Words or lines: it grows by whole ones, from the one clicked,
                        // whichever way the pointer goes.
                        const auto [from, to] = unitAt(s, abs, col);
                        const bool lines = clicks_ >= 3;
                        if (std::make_pair(abs, col) >= std::make_pair(anchor_row_, anchor_from_)) {
                            sel.a_row = anchor_row_;
                            sel.a_col = anchor_from_;
                            sel.b_row = lines ? std::max(lineEnd(s, abs), anchor_end_row_) : abs;
                            sel.b_col = lines ? s.cols() - 1 : std::max(to, abs == anchor_row_ ? anchor_to_ : to);
                        } else {
                            sel.a_row = anchor_end_row_;
                            sel.a_col = anchor_to_;
                            sel.b_row = lines ? lineStart(s, abs) : abs;
                            sel.b_col = from;
                        }
                    }
                    return 0;
                });
                if (up) selecting_ = false;
                XApplication::requestFrame();
                return true;
            }
            return down || up;
        }
        // The wheel: to a program that asked for the mouse; else back through the
        // scrollback; on a full-screen program's alternate screen (no scrollback
        // there), the arrow keys, as xterm does.
        if (ev.type_ == InputEventType::MouseWheel) {
            const int steps = ev.value_b_ > 0 ? 3 : ev.value_b_ < 0 ? -3 : 0;
            if (!steps) return true;
            float mx = 0, my = 0;
            XApplication::cursorPosition(mx, my);
            const auto [row, col] = grid_->cellAt(mx, my);
            const int mode = term->withScreen([](const fbx::term::Screen& s, int back) { return back == 0 ? s.mouseMode() : 0; });
            if (mode && !(ev.modifiers_ & 1)) {
                for (int i = 0; i < std::abs(steps); ++i) reportMouse(*term, steps < 0 ? 64 : 65, row, col, true, false);
                return true;
            }
            std::string keys;
            term->withScreenMut([&](fbx::term::Screen& s, int& back) {
                if (s.altScreen()) {
                    const std::string up = s.appCursorKeys() ? "\x1bOA" : "\x1b[A", down = s.appCursorKeys() ? "\x1bOB" : "\x1b[B";
                    for (int i = 0; i < std::abs(steps); ++i) keys += steps < 0 ? up : down;
                } else {
                    back = std::clamp(back - steps, 0, static_cast<int>(s.scrollback().size()));
                }
                return 0;
            });
            term->sendText(keys);
            XApplication::requestFrame();
            return true;
        }
        if (ev.type_ != InputEventType::KeyPress || ev.value_b_ == 0)
            return false;

        const int32_t key   = ev.value_a_;
        const bool    ctrl  = (ev.modifiers_ & 2) != 0;
        const bool    shift = (ev.modifiers_ & 1) != 0;

        // Ctrl+Shift+F: find, in the scrollback and on the screen. Typing changes what's
        // looked for (the newest match first); Enter or Up goes to an older one,
        // Shift+Enter or Down a newer, Esc stops. The match is the selection: shown, and
        // Ctrl+Shift+C copies it.
        if (ctrl && shift && key == 33) {
            if (!term->search.on) {
                term->search = {};
                term->search.on = true;
            } else {
                runSearch(*term, -1);
            }
            XApplication::requestFrame();
            return true;
        }
        if (term->search.on && !(ctrl && shift && key == 46)) {
            auto& f = term->search;
            if (key == 1) {
                f.on = false;
            } else if ((key == 28 && !shift) || key == 103) {
                runSearch(*term, -1);
            } else if (key == 28 || key == 108) {
                runSearch(*term, +1);
            } else if (key == 14) {
                while (!f.query.empty() && (static_cast<unsigned char>(f.query.back()) & 0xC0) == 0x80) f.query.pop_back();
                if (!f.query.empty()) f.query.pop_back();
                runSearch(*term, 0);
            } else if (!ctrl && ev.char_value_ >= 0x20 && ev.char_value_ < 0x7F) {
                f.query += static_cast<char>(ev.char_value_);
                runSearch(*term, 0);
            }
            XApplication::requestFrame();
            return true;
        }
        // Ctrl+Shift+C — copy
        if (ctrl && shift && key == 46) {
            const std::string text = term->getOutput();
            if (!text.empty())
                if (auto* bus = XApplication::getBus()) Clipboard::setString(*bus, text);
            return true;
        }
        // Ctrl+Shift+V — paste
        if (ctrl && shift && key == 47) {
            pasteClipboard(term);
            return true;
        }
        // Shift+Page Up/Down: the scrollback, a screen at a time.
        if (shift && !ctrl && (key == 104 || key == 109)) {
            term->withScreenMut([&](fbx::term::Screen& s, int& back) {
                if (!s.altScreen())
                    back = std::clamp(back + (key == 104 ? 1 : -1) * std::max(1, s.rows() - 1), 0, static_cast<int>(s.scrollback().size()));
                return 0;
            });
            XApplication::requestFrame();
            return true;
        }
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
        // Ctrl+Shift+W — detach/close current pane
        if (ctrl && shift && key == 17) {
            uint32_t sid = term->sessionId();
            if (sid) {
                detachSession(sid);
                // If it was primary, switch to next available
                if (sid == g_primary_id) {
                    g_primary_id = 0;
                    for (auto& s : g_sessions) {
                        if (s.id != sid) { g_primary_id = s.id; break; }
                    }
                }
                if (sid == g_secondary_id) {
                    g_secondary_id = 0;
                    g_split = SplitMode::Single;
                }
                if (g_rebuild_tabs)  g_rebuild_tabs();
                if (g_rebuild_panes) g_rebuild_panes();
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

        // Anything else: as xterm sends it, and the view comes back down to the screen.
        const bool app_cursor = term->withScreenMut([](fbx::term::Screen& s, int& back) {
            back = 0;
            return s.appCursorKeys();
        });
        const std::string bytes = keyBytes(key, ev.char_value_, ev.modifiers_, app_cursor);
        if (bytes.empty()) return false;
        clearSelection(*term);
        term->sendText(bytes);
        return true;
    }

    SemanticNode getSemanticTree() const noexcept override {
        return Element::getSemanticTree();
    }

private:
    // A shown row's place in the screen's absolute numbering.
    static uint64_t absoluteRow(const fbx::term::Screen& s, int back, int row) {
        const int64_t top = static_cast<int64_t>(s.dropped()) + static_cast<int64_t>(s.altScreen() ? 0 : s.scrollback().size()) - back;
        return static_cast<uint64_t>(std::max<int64_t>(0, top + row));
    }
    // What a double-click (a word: the run of non-blanks there) or triple-click (the
    // line) takes at a place: its first and last columns.
    std::pair<int, int> unitAt(const fbx::term::Screen& s, uint64_t abs, int col) const {
        const fbx::term::Line* line = s.absoluteLine(abs);
        if (!line || line->empty()) return {col, col};
        if (clicks_ >= 3) return {0, static_cast<int>(line->size()) - 1};
        const auto word = [&](int c) {
            return c >= 0 && c < static_cast<int>(line->size()) && (*line)[static_cast<size_t>(c)].ch != U' ';
        };
        int from = col, to = col;
        if (word(col)) {
            while (word(from - 1)) --from;
            while (word(to + 1)) ++to;
        }
        return {from, to};
    }
    // The first and last screen lines of the program's line at abs (they differ when
    // it wrapped).
    static uint64_t lineStart(const fbx::term::Screen& s, uint64_t abs) {
        while (abs > 0) {
            const fbx::term::Line* prev = s.absoluteLine(abs - 1);
            if (!prev || prev->empty() || !prev->back().wrapped) break;
            --abs;
        }
        return abs;
    }
    static uint64_t lineEnd(const fbx::term::Screen& s, uint64_t abs) {
        for (const fbx::term::Line* l = s.absoluteLine(abs); l && !l->empty() && l->back().wrapped; l = s.absoluteLine(abs)) {
            if (!s.absoluteLine(abs + 1)) break;
            ++abs;
        }
        return abs;
    }
    // The address at a place: its cell's OSC 8 link, else an http(s) address in the
    // program's line there (over its wraps) that the place is in; "" if none.
    static std::string urlAt(const fbx::term::Screen& s, uint64_t abs, int col) {
        const fbx::term::Line* here = s.absoluteLine(abs);
        if (!here || col < 0 || col >= static_cast<int>(here->size())) return {};
        if (const uint16_t n = (*here)[static_cast<size_t>(col)].link) return s.link(n);
        // The line as text, and where each cell's character starts in it.
        const uint64_t first = lineStart(s, abs), last = lineEnd(s, abs);
        std::string text;
        size_t at = std::string::npos;
        for (uint64_t r = first; r <= last; ++r) {
            const fbx::term::Line* line = s.absoluteLine(r);
            if (!line) break;
            for (size_t c = 0; c < line->size(); ++c) {
                if (r == abs && static_cast<int>(c) == col) at = text.size();
                const fbx::term::Cell& cell = (*line)[c];
                if (cell.width == 0) continue;
                if (cell.ch < 0x80) text += static_cast<char>(cell.ch);
                else text += '\x01';   // (not part of an address: ends one)
            }
        }
        if (at == std::string::npos) return {};
        const auto inUrl = [](char c) { return c > ' ' && c < 0x7f && c != '"' && c != '<' && c != '>' && c != '`'; };
        size_t b = at, e = at;
        if (!inUrl(text[at])) return {};
        while (b > 0 && inUrl(text[b - 1])) --b;
        while (e + 1 < text.size() && inUrl(text[e + 1])) ++e;
        std::string word = text.substr(b, e - b + 1);
        const size_t scheme = std::min(word.find("https://"), word.find("http://"));
        if (scheme == std::string::npos || b + scheme > at) return {};
        word = word.substr(scheme);
        // Punctuation that ends a sentence or closes a bracket isn't part of it.
        while (!word.empty() && std::string_view(".,;:!?)]}'").find(word.back()) != std::string_view::npos) {
            if (word.back() == ')' && word.find('(') != std::string::npos) break;
            word.pop_back();
        }
        return word.find("://") + 3 < word.size() ? word : std::string();
    }
    // Opened by the compositor (we're sandboxed): in the request, or in a shared-
    // memory file with it when it's longer than one holds (a sign-in address is).
    static void openUrl(const std::string& url) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        if (url.size() < sizeof(XBusMessage::payload_)) {
            bus->Call("com.freebsdx.Terminal", static_cast<uint32_t>(TerminalOpcode::OpenUrl),
                      {reinterpret_cast<const uint8_t*>(url.c_str()), url.size() + 1}, nullptr);
            return;
        }
        fbx::xserver::UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
        if (!fd || ::ftruncate(fd.get(), static_cast<off_t>(url.size())) != 0 ||
            ::pwrite(fd.get(), url.data(), url.size(), 0) != static_cast<ssize_t>(url.size()))
            return;
        bus->Call("com.freebsdx.Terminal", static_cast<uint32_t>(TerminalOpcode::OpenUrl), {}, nullptr, std::move(fd));
    }
    // Finding: dir 0 when what's looked for changed (the match at or before the one
    // shown, else the newest), -1 an older one, +1 a newer (round the ends). The match
    // is selected, and the view scrolled to it if it's off the screen.
    static void runSearch(TerminalWidget& t, int dir) {
        auto& f = t.search;
        const auto m = t.withScreen([&](const fbx::term::Screen& s, int) { return s.findAll(f.query); });
        f.total = static_cast<int>(m.size());
        if (m.empty()) {
            f.index = -1;
            t.selection.on = false;
            return;
        }
        const int n = static_cast<int>(m.size());
        const auto at = f.has_at ? std::make_pair(f.at_row, f.at_col) : std::make_pair(UINT64_MAX, 0);
        int i = -1;
        for (int k = 0; k < n; ++k)
            if (std::make_pair(m[static_cast<size_t>(k)].first, m[static_cast<size_t>(k)].first_col) <= at) i = k;
        if (dir == 0) {
            if (i < 0) i = 0;
        } else {
            const bool exact = i >= 0 && std::make_pair(m[static_cast<size_t>(i)].first, m[static_cast<size_t>(i)].first_col) == at;
            i = dir < 0 ? (exact ? i - 1 : i) : i + 1;
            i = ((i % n) + n) % n;
        }
        const auto& r = m[static_cast<size_t>(i)];
        f.index = i;
        f.has_at = true;
        f.at_row = r.first;
        f.at_col = r.first_col;
        t.selection.on = true;
        t.selection.a_row = r.first;
        t.selection.a_col = r.first_col;
        t.selection.b_row = r.last;
        t.selection.b_col = r.last_col;
        t.withScreenMut([&](fbx::term::Screen& s, int& back) {
            if (s.altScreen()) return 0;
            const int64_t top0 = static_cast<int64_t>(s.dropped()) + static_cast<int64_t>(s.scrollback().size());
            const int64_t shown = top0 - back;
            if (static_cast<int64_t>(r.first) >= shown && static_cast<int64_t>(r.last) < shown + s.rows()) return 0;
            back = static_cast<int>(std::clamp<int64_t>(top0 - (static_cast<int64_t>(r.first) - s.rows() / 3), 0,
                                                       static_cast<int64_t>(s.scrollback().size())));
            return 0;
        });
    }
    static void clearSelection(TerminalWidget& t) {
        if (!t.selection.on) return;
        t.selection.on = false;
        XApplication::requestFrame();
    }
    // The selection to the clipboard, then no longer shown selected.
    static void copySelection(const std::shared_ptr<TerminalWidget>& term) {
        const std::string text = term->getOutput();
        if (!text.empty())
            if (auto* bus = XApplication::getBus()) Clipboard::setString(*bus, text);
        clearSelection(*term);
    }
    // All of it selected: the scrollback and the screen.
    static void selectAll(TerminalWidget& t) {
        t.withScreen([&](const fbx::term::Screen& s, int) {
            auto& sel = t.selection;
            sel.a_row = s.dropped();
            sel.a_col = 0;
            sel.b_row = s.dropped() + (s.altScreen() ? 0 : s.scrollback().size()) + static_cast<uint64_t>(std::max(0, s.rows() - 1));
            sel.b_col = std::max(0, s.cols() - 1);
            sel.on = true;
            return 0;
        });
        XApplication::requestFrame();
    }
    // The right button's menu, where it was pressed.
    static void showMenu(const std::shared_ptr<TerminalWidget>& term, float x, float y) {
        std::weak_ptr<TerminalWidget> weak = term;
        std::vector<MenuItem> items;
        MenuItem copy{"Copy", [weak] { if (auto t = weak.lock()) copySelection(t); }};
        copy.disabled = !term->selection.on;
        items.push_back(std::move(copy));
        items.push_back({"Paste", [weak] { if (auto t = weak.lock()) pasteClipboard(t); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Select all", [weak] { if (auto t = weak.lock()) selectAll(*t); }});
        items.push_back({"Find", [weak] {
            auto t = weak.lock();
            if (!t || t->search.on) return;
            t->search = {};
            t->search.on = true;
            XApplication::requestFrame();
        }});
        if (fbx::xrender::FontManager::hasXHangulMono()) {
            items.push_back(MenuItem::sep());
            items.push_back({g_x_hangul_mono ? "Use the standard font" : "Use X Hangul Mono", [] { setTermFont(!g_x_hangul_mono, true); }});
        }
        Menu::showAt(x, y, std::move(items));
    }
    static void pasteClipboard(const std::shared_ptr<TerminalWidget>& term) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        std::weak_ptr<TerminalWidget> weak = term;
        Clipboard::getString(*bus, [weak](const std::string& text) {
            auto t = weak.lock();
            if (!t) return;
            const bool bracketed = t->withScreen([](const fbx::term::Screen& s, int) { return s.bracketedPaste(); });
            t->sendText(pasteBytes(text, bracketed));
        });
    }
    // A mouse event for a program that asked for them: SGR form (1006) if it said
    // so, else the old one (cells up to 223). b: 0 left, 1 middle, 2 right, 64/65 wheel.
    static void reportMouse(TerminalWidget& t, int b, int row, int col, bool press, bool motion) {
        const bool sgr = t.withScreen([](const fbx::term::Screen& s, int) { return s.mouseSgr(); });
        const int code = b + (motion ? 32 : 0);
        std::string out;
        if (sgr) {
            out = "\x1b[<" + std::to_string(code) + ";" + std::to_string(col + 1) + ";" + std::to_string(row + 1) + (press ? "M" : "m");
        } else {
            if (col > 222 || row > 222) return;
            out = "\x1b[M";
            out += static_cast<char>(32 + (press ? code : 3));
            out += static_cast<char>(32 + col + 1);
            out += static_cast<char>(32 + row + 1);
        }
        t.sendText(out);
    }
    // The system input method, for typing Hangul (and the rest): on while the terminal
    // has the keyboard; 한/영 or Shift+Space switches it, as in any text field.
    void activateIme() noexcept {
        if (auto* bus = XApplication::getBus()) {
            IMEActivateRequest req{};
            req.locale_ = 0;   // (the system default)
            bus->Call("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Activate),
                      {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [](const XBusMessage&) {});
        }
    }
    void deactivateIme() noexcept {
        if (auto* bus = XApplication::getBus())
            bus->Call("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Deactivate), {}, [](const XBusMessage&) {});
    }

    std::shared_ptr<RenderTermGrid> grid_;
    fbx::shared::ImeText ime_text_;
    bool selecting_ = false, reporting_drag_ = false;
    int clicks_ = 0, last_row_ = -1, last_col_ = -1;
    uint64_t anchor_row_ = 0, anchor_end_row_ = 0;   // the word or line a double/triple click took
    int anchor_from_ = 0, anchor_to_ = 0;
    std::chrono::steady_clock::time_point last_click_{};
};

std::shared_ptr<Element> TerminalWidget::createElement() noexcept {
    return std::make_shared<TerminalElement>(
        std::static_pointer_cast<TerminalWidget>(shared_from_this()));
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

            // Close (×) button — detaches the session
            auto close_btn = std::make_shared<ButtonWidget>(
                std::make_shared<TextWidget>("×", 10.0f),
                [=]() {
                    detachSession(sid);
                    g_sessions.erase(
                        std::remove_if(g_sessions.begin(), g_sessions.end(),
                            [sid](const SessionInfo& s){ return s.id == sid; }),
                        g_sessions.end());
                    g_pane_widgets.erase(sid);
                    if (g_primary_id == sid) {
                        g_primary_id = g_sessions.empty() ? 0 : g_sessions[0].id;
                        if (g_primary_id) attachSession(g_primary_id);
                    }
                    // (also when the split's other side has just become the main one)
                    if (g_secondary_id == sid || (g_secondary_id && g_secondary_id == g_primary_id)) {
                        g_secondary_id = 0;
                        g_split = SplitMode::Single;
                    }
                    if (g_rebuild_tabs)  g_rebuild_tabs();
                    if (g_rebuild_panes) g_rebuild_panes();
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
                    fbx::xkit::tr("No sessions.  Press Ctrl+Shift+N or click \"+ New\"."), 13.0f);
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

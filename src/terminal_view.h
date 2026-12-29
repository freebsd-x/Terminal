// A terminal's view: the emulator (vt.h) with its session's output in it, drawn, selected
// from, searched and typed into. The session is the desktop's (com.freebsdx.Terminal). The
// Terminal has one in each pane; Code has one below the text.
#pragma once

#include "vt.h"

#include <shared/protocol.h>
#include <xkit/widget.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace fbx::termview {

using fbx::xkit::Element;
using fbx::xkit::Widget;

// Bytes for the session's program, as if typed.
void sendInput(uint32_t session_id, const char* data, size_t n);

// The font of them all: the standard monospace, or X Hangul Mono; with `save`, kept in the
// app's settings. offerFonts(): the right button's menu has the choice (its files must have
// been opened before the sandbox).
void setTermFont(bool x_hangul_mono, bool save);
void offerFonts();

// A session's screen: the emulator (vt.h) fed with its output, sending what's typed
// (and the emulator's answers) back as SendInput calls. The PTY is the service's.

class TerminalWidget : public Widget {
public:
    explicit TerminalWidget(uint32_t session_id) noexcept
        : session_id_(session_id), screen_(80, 24) {}

    uint32_t sessionId() const noexcept { return session_id_; }

    // What its program printed.
    void appendOutput(const uint8_t* data, size_t n) noexcept;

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

    // Asked for each key pressed, before it goes to the program: true, and it was the app's.
    std::function<bool(TerminalWidget&, const fbx::shared::InputMessage&)> onKey;
    // Whether it takes the keyboard when it comes on the screen (typing goes to the one clicked).
    std::function<bool(TerminalWidget&)> takesKeyboard;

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

}  // namespace fbx::termview

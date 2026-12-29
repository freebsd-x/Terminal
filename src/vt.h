// vt.h — the terminal's screen: an xterm-compatible emulator, no UI in it.
//
// Bytes from the program (UTF-8 text and escape sequences) go in through feed();
// what to draw comes out as a grid of cells, a cursor, and the modes the keyboard
// side needs (application cursor keys, bracketed paste, mouse reporting). Answers
// the program asks for (cursor position, device attributes, colours) collect in
// replies(), for the caller to send back.
//
// What it does: printing with auto-wrap and wide (CJK, emoji) cells; C0 controls;
// cursor movement; erase in line and display; insert and delete of characters and
// lines; scroll regions; SGR (bold, dim, italic, underline, blink, inverse, hidden,
// strikethrough; 16, 256 and 24-bit colours); the alternate screen (47, 1047,
// 1049); saved cursor; tab stops; DEC line drawing; scrollback of the main screen;
// DSR, DA1, DA2, XTVERSION and OSC 10/11 colour queries; OSC 0/2 titles.

#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::term {

// A colour: the default (foreground or background, as used), one of the 256 of the
// palette, or 24-bit RGB.
struct Color {
    enum Kind : uint8_t { Default, Indexed, Rgb } kind = Default;
    uint8_t index = 0;
    uint8_t r = 0, g = 0, b = 0;
    bool operator==(const Color&) const = default;
    static Color indexed(uint8_t i) { Color c; c.kind = Indexed; c.index = i; return c; }
    static Color rgb(uint8_t r, uint8_t g, uint8_t b) { Color c; c.kind = Rgb; c.r = r; c.g = g; c.b = b; return c; }
};

enum Attr : uint16_t {
    kBold = 1, kDim = 2, kItalic = 4, kUnderline = 8, kBlink = 16, kInverse = 32, kHidden = 64, kStrike = 128,
};

struct Style {
    Color fg, bg;
    uint16_t attrs = 0;
    bool operator==(const Style&) const = default;
};

// One place on the screen. A wide character takes two: the first holds it
// (width 2), the second is its continuation (width 0, ch 0).
struct Cell {
    char32_t ch = U' ';
    uint8_t width = 1;
    // On a line's last cell: the text went on into the next line by auto-wrap (it's
    // one line of the program's, for copying and selecting).
    bool wrapped = false;
    uint16_t link = 0;   // an OSC 8 hyperlink this is part of: Screen::link(n); 0 none
    Style style;
    bool operator==(const Cell&) const = default;
};

using Line = std::vector<Cell>;

// How many cells a character takes: 0 (combining), 1, or 2 (wide).
[[nodiscard]] int charWidth(char32_t c);

class Screen {
public:
    Screen(int cols, int rows);

    void feed(std::string_view bytes);
    void resize(int cols, int rows);

    [[nodiscard]] int cols() const { return cols_; }
    [[nodiscard]] int rows() const { return rows_; }
    [[nodiscard]] const Line& line(int row) const { return lines()[static_cast<size_t>(row)]; }
    [[nodiscard]] int cursorRow() const { return cur_.row; }
    [[nodiscard]] int cursorCol() const { return std::min(cur_.col, cols_ - 1); }
    [[nodiscard]] bool cursorVisible() const { return cursor_visible_; }
    [[nodiscard]] bool altScreen() const { return alt_active_; }

    // Lines scrolled off the top of the main screen, oldest first.
    [[nodiscard]] const std::deque<Line>& scrollback() const { return scrollback_; }
    // How many lines have gone off the top of the scrollback (its limit): with it, a
    // line's place in everything ever shown (dropped + its index) stays the same as
    // more scrolls in, which is what a selection holds on to.
    [[nodiscard]] uint64_t dropped() const { return dropped_; }
    // The text of lines [first, last] in that numbering (scrollback, then the screen),
    // from column first_col of the first to last_col of the last (inclusive); trailing
    // blanks of each line left out, lines joined with '\n' (but those that wrapped
    // into the next joined as they were).
    [[nodiscard]] std::string textBetween(uint64_t first, int first_col, uint64_t last, int last_col) const;
    // That numbering's line, or null if it's gone.
    [[nodiscard]] const Line* absoluteLine(uint64_t n) const;
    // Where `query` (UTF-8; ASCII case ignored) is, in the scrollback and screen (the
    // alternate screen alone while it's shown), oldest first: rows joined where they
    // wrapped, so a match may go on into the next row. Absolute rows; last_col is a
    // wide character's second cell. At most kMaxMatches.
    struct Match {
        uint64_t first = 0;
        int first_col = 0;
        uint64_t last = 0;
        int last_col = 0;
    };
    static constexpr size_t kMaxMatches = 10000;
    [[nodiscard]] std::vector<Match> findAll(std::string_view query) const;

    // Modes the keyboard and mouse side looks at.
    [[nodiscard]] bool appCursorKeys() const { return app_cursor_; }
    [[nodiscard]] bool bracketedPaste() const { return bracketed_paste_; }
    [[nodiscard]] int mouseMode() const { return mouse_mode_; }      // 0, 1000, 1002, 1003
    [[nodiscard]] bool mouseSgr() const { return mouse_sgr_; }       // 1006
    [[nodiscard]] bool focusEvents() const { return focus_events_; } // 1004

    // Answers to send back to the program, taken (emptied) by the caller.
    [[nodiscard]] std::string takeReplies() { return std::exchange(replies_, {}); }
    [[nodiscard]] const std::string& title() const { return title_; }
    // Bumped whenever anything shown changes, for redrawing only when it has.
    [[nodiscard]] uint64_t version() const { return version_; }
    bool takeBell() { return std::exchange(bell_, false); }
    // Text a program put on the clipboard (OSC 52), taken (emptied) by the caller.
    // (Asking for the clipboard's contents is never answered: what other programs
    // copied isn't the program's to read.)
    [[nodiscard]] std::string takeClipboard() { return std::exchange(clipboard_, {}); }
    // An OSC 8 hyperlink's address, by a cell's link number ("" for 0 or unknown).
    [[nodiscard]] const std::string& link(uint16_t n) const;
    static constexpr size_t kMaxOsc52 = 8u << 20;   // (its base64)

    // The screen as text, a line each, trailing blanks dropped (copying, tests).
    [[nodiscard]] std::string text() const;
    [[nodiscard]] std::string lineText(int row) const;

    static constexpr size_t kMaxScrollback = 5000;

private:
    struct Cursor {
        int row = 0, col = 0;
        bool pending_wrap = false;   // at the right edge, the next character wraps first
        Style style;
        bool line_drawing = false;   // G0 is DEC special graphics
    };
    enum class State { Ground, Escape, EscapeIntermediate, Csi, Osc, OscEscape, String, StringEscape };

    std::vector<Line>& lines() { return alt_active_ ? alt_ : main_; }
    const std::vector<Line>& lines() const { return alt_active_ ? alt_ : main_; }
    Line blankLine() const;
    Cell blankCell() const;

    void byte(uint8_t b);
    void codepoint(char32_t c);
    void print(char32_t c);
    void control(uint8_t b);
    void escDispatch(uint8_t final);
    void csiDispatch(uint8_t final);
    void oscDispatch();
    void sgr();

    void lineFeed();
    void reverseIndex();
    void carriageReturn() { cur_.col = 0; cur_.pending_wrap = false; }
    void scrollUp(int top, int bottom, int n);
    void scrollDown(int top, int bottom, int n);
    void eraseCells(int row, int from, int to);   // [from, to)
    static void mend(Line& line);
    void reflowMain(int cols);
    void moveTo(int row, int col);
    void setMode(int mode, bool priv, bool on);
    void switchAlt(bool on, bool save_cursor, bool clear);
    void saveCursor() { saved_ = cur_; }
    void restoreCursor();
    void touch() { ++version_; }
    int param(size_t i, int fallback) const;

    int cols_, rows_;
    std::vector<Line> main_, alt_;
    std::deque<Line> scrollback_;
    uint64_t dropped_ = 0;
    bool alt_active_ = false;
    Cursor cur_, saved_, saved_main_;
    int top_ = 0, bottom_;               // scroll region, inclusive
    std::vector<bool> tabs_;
    bool autowrap_ = true, origin_ = false, insert_ = false;
    bool cursor_visible_ = true, app_cursor_ = false, bracketed_paste_ = false;
    int mouse_mode_ = 0;
    bool mouse_sgr_ = false, focus_events_ = false;

    State state_ = State::Ground;
    std::vector<int> params_;
    std::vector<bool> sub_;              // each of them: came after ':', part of the one before
    bool param_started_ = false, next_sub_ = false;
    void newParam(int v) { params_.push_back(v); sub_.push_back(next_sub_); }
    std::string intermediates_;          // private markers (? > = <) and intermediates
    std::string osc_;
    char32_t utf8_cp_ = 0;
    char32_t utf8_least_ = 0;     // (of as many bytes)
    int utf8_left_ = 0;
    char32_t last_printed_ = 0;

    std::string replies_, title_, clipboard_;
    std::vector<std::string> links_;   // OSC 8 addresses, 1-based in cells
    uint16_t cur_link_ = 0;
    uint64_t version_ = 0;
    bool bell_ = false;
};

}  // namespace fbx::term

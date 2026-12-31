// vt.cc — see vt.h.

#include "vt.h"
#include "shared/letter_case.h"
#include "shared/marked_letters.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace fbx::term {

namespace {

struct Range {
    char32_t lo, hi;
};

// Wide: East Asian Wide and Fullwidth, and the emoji most programs print.
constexpr Range kWide[] = {
    {0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3},
    {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2630, 0x2637}, {0x2648, 0x2653}, {0x267F, 0x267F}, {0x268A, 0x268F}, {0x2693, 0x2693}, {0x26A1, 0x26A1},
    {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4}, {0x26EA, 0x26EA},
    {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B},
    {0x2728, 0x2728}, {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797},
    {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x2E80, 0x303E},
    {0x3041, 0x3247}, {0x3250, 0x9FFF}, {0xA000, 0xA4CF}, {0xA960, 0xA97F}, {0xAC00, 0xD7A3},
    {0xF900, 0xFAFF}, {0xFE10, 0xFE19}, {0xFE30, 0xFE6F}, {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x16FE0, 0x18DF2}, {0x1AFF0, 0x1B2FB}, {0x1D300, 0x1D376}, {0x1F004, 0x1F004},
    {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A}, {0x1F200, 0x1F265}, {0x1F300, 0x1F320},
    {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C}, {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA}, {0x1F3CF, 0x1F3D3},
    {0x1F3E0, 0x1F3F0}, {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E}, {0x1F440, 0x1F440}, {0x1F442, 0x1F4FC},
    {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E}, {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A}, {0x1F595, 0x1F596},
    {0x1F5A4, 0x1F5A4}, {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5}, {0x1F6CC, 0x1F6CC}, {0x1F6D0, 0x1F6D2},
    {0x1F6D5, 0x1F6D8}, {0x1F6DC, 0x1F6DF}, {0x1F6EB, 0x1F6EC}, {0x1F6F4, 0x1F6FC}, {0x1F7E0, 0x1F7EB}, {0x1F7F0, 0x1F7F0}, {0x1F90C, 0x1F93A},
    {0x1F93C, 0x1F945}, {0x1F947, 0x1F9FF}, {0x1FA70, 0x1FAFF}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD},
};

// Zero width: combining marks, joiners, variation selectors.
constexpr Range kZero[] = {
    {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x05BF, 0x05BF}, {0x05C1, 0x05C2}, {0x05C4, 0x05C5}, {0x05C7, 0x05C7}, {0x0610, 0x061A},
    {0x061C, 0x061C}, {0x064B, 0x065F}, {0x0670, 0x0670}, {0x06D6, 0x06DC}, {0x06DF, 0x06E4}, {0x06E7, 0x06E8}, {0x06EA, 0x06ED}, {0x0E31, 0x0E31},
    {0x0E34, 0x0E3A}, {0x0E47, 0x0E4E}, {0x1160, 0x11FF}, {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x200B, 0x200F},
    {0x202A, 0x202E}, {0x2060, 0x206F}, {0x20D0, 0x20FF}, {0x302A, 0x302D}, {0x3099, 0x309A}, {0xD7B0, 0xD7FF}, {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F},
    {0xFEFF, 0xFEFF}, {0xE0100, 0xE01EF},
};

bool inRanges(char32_t c, const Range* begin, const Range* end) {
    const Range* it = std::upper_bound(begin, end, c, [](char32_t v, const Range& r) { return v < r.lo; });
    return it != begin && c <= (it - 1)->hi;
}

// DEC special graphics (ESC ( 0): what `lqqk` and the like draw.
char32_t lineDrawing(char32_t c) {
    switch (c) {
        case '`': return U'◆'; case 'a': return U'▒'; case 'f': return U'°'; case 'g': return U'±';
        case 'j': return U'┘'; case 'k': return U'┐'; case 'l': return U'┌'; case 'm': return U'└';
        case 'n': return U'┼'; case 'o': return U'⎺'; case 'p': return U'⎻'; case 'q': return U'─';
        case 'r': return U'⎼'; case 's': return U'⎽'; case 't': return U'├'; case 'u': return U'┤';
        case 'v': return U'┴'; case 'w': return U'┬'; case 'x': return U'│'; case 'y': return U'≤';
        case 'z': return U'≥'; case '{': return U'π'; case '|': return U'≠'; case '}': return U'£';
        case '~': return U'·';
        default: return c;
    }
}

void appendUtf8(std::string& out, char32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

// A Korean letter and the part that comes after it, as one: ᄒ + ᅡ = 하, 하 + ᆫ = 한. 0: they aren't.
char32_t syllable(char32_t before, char32_t part) {
    if (before >= 0x1100 && before <= 0x1112 && part >= 0x1161 && part <= 0x1175) return 0xAC00 + ((before - 0x1100) * 21 + (part - 0x1161)) * 28;
    if (before >= 0xAC00 && before <= 0xD7A3 && (before - 0xAC00) % 28 == 0 && part > 0x11A7 && part <= 0x11C2) return before + (part - 0x11A7);
    return 0;
}

}  // namespace

int charWidth(char32_t c) {
    if (c < 0x20 || (c >= 0x7F && c < 0xA0)) return 0;
    if (c < 0x300) return 1;
    if (inRanges(c, std::begin(kZero), std::end(kZero))) return 0;
    if (inRanges(c, std::begin(kWide), std::end(kWide))) return 2;
    return 1;
}

Screen::Screen(int cols, int rows) : cols_(std::max(1, cols)), rows_(std::max(1, rows)), bottom_(rows_ - 1) {
    main_.assign(static_cast<size_t>(rows_), blankLine());
    alt_ = main_;
    tabs_.assign(static_cast<size_t>(cols_), false);
    for (int c = 8; c < cols_; c += 8) tabs_[static_cast<size_t>(c)] = true;
}

Cell Screen::blankCell() const {
    // Erasing fills with the current background (xterm's "bce"), nothing else of the style.
    Cell c;
    c.style.bg = cur_.style.bg;
    return c;
}

Line Screen::blankLine() const { return Line(static_cast<size_t>(cols_), blankCell()); }

void Screen::reflowMain(int cols) {
    Cursor& mc = alt_active_ ? saved_main_ : cur_;
    const auto plain = [](const Cell& c) { return c == Cell{}; };
    // The program's lines (rows joined where they wrapped), scrollback first, down to
    // the last row with anything on it or the cursor; and where the cursor is.
    int last = std::clamp(mc.row, 0, rows_ - 1);
    for (int r = rows_ - 1; r > last; --r)
        if (!std::all_of(main_[static_cast<size_t>(r)].begin(), main_[static_cast<size_t>(r)].end(), plain)) {
            last = r;
            break;
        }
    std::vector<Line> logical;
    size_t cur_line = 0, cur_off = 0;
    bool cursor_in_acc = false;
    Line acc;
    const auto take = [&](const Line& l, bool cursor_row) {
        if (cursor_row) {
            cur_line = logical.size();
            cur_off = acc.size() + static_cast<size_t>(std::min(mc.col, static_cast<int>(l.size())));
            cursor_in_acc = true;
        }
        const bool continues = !l.empty() && l.back().wrapped;
        acc.insert(acc.end(), l.begin(), l.end());
        if (continues) {
            acc.back().wrapped = false;
            return;
        }
        size_t keep = acc.size();
        while (keep > 0 && plain(acc[keep - 1])) --keep;
        if (cursor_in_acc) keep = std::max(keep, std::min(cur_off, acc.size()));
        acc.resize(keep);
        logical.push_back(std::move(acc));
        acc.clear();
        cursor_in_acc = false;
    };
    for (const Line& l : scrollback_) take(l, false);
    for (int r = 0; r <= last; ++r) take(main_[static_cast<size_t>(r)], r == mc.row);
    if (!acc.empty() || cursor_in_acc) {   // (a last row that said it wrapped)
        logical.push_back(std::move(acc));
        acc.clear();
    }
    // Wrapped again at the new width.
    std::vector<Line> out;
    int new_row = 0, new_col = 0;
    for (size_t i = 0; i < logical.size(); ++i) {
        const Line& l = logical[i];
        Line row;
        const auto finish = [&](bool wrapped) {
            row.resize(static_cast<size_t>(cols), Cell{});
            row.back().wrapped = wrapped;
            out.push_back(std::move(row));
            row.clear();
        };
        size_t pos = 0;
        while (pos < l.size()) {
            const Cell& c = l[pos];
            if (c.width == 0) {   // (a wrap's padding, or a lone half: nothing)
                if (i == cur_line && pos == cur_off) {
                    new_row = static_cast<int>(out.size());
                    new_col = static_cast<int>(row.size());
                }
                ++pos;
                continue;
            }
            const size_t need = c.width == 2 ? 2 : 1;
            if (row.size() + need > static_cast<size_t>(cols)) {
                if (!row.empty() && need == 2 && row.size() < static_cast<size_t>(cols)) {
                    Cell pad{};
                    pad.ch = 0;
                    pad.width = 0;
                    row.push_back(pad);
                }
                finish(true);
            }
            if (i == cur_line && pos == cur_off) {
                new_row = static_cast<int>(out.size());
                new_col = static_cast<int>(row.size());
            }
            row.push_back(c);
            if (need == 2) row.push_back(pos + 1 < l.size() ? l[pos + 1] : Cell{});
            pos += need == 2 ? 2 : 1;
        }
        if (i == cur_line && cur_off >= l.size()) {
            // Past the text (after a prompt's space): as far past where it ends.
            size_t col = row.size() + (cur_off - l.size());
            while (col >= static_cast<size_t>(cols)) {
                finish(true);
                col -= static_cast<size_t>(cols);
            }
            new_row = static_cast<int>(out.size());
            new_col = static_cast<int>(col);
        }
        finish(false);
    }
    // The last rows_ on the screen (the cursor's row among them), the rest scrollback.
    size_t top = out.size() > static_cast<size_t>(rows_) ? out.size() - static_cast<size_t>(rows_) : 0;
    top = std::min(top, static_cast<size_t>(new_row));
    scrollback_.assign(std::make_move_iterator(out.begin()), std::make_move_iterator(out.begin() + static_cast<long>(top)));
    while (scrollback_.size() > kMaxScrollback) {
        scrollback_.pop_front();
        ++dropped_;
    }
    main_.clear();
    for (size_t r = top; r < out.size() && main_.size() < static_cast<size_t>(rows_); ++r) main_.push_back(std::move(out[r]));
    while (main_.size() < static_cast<size_t>(rows_)) main_.push_back(Line(static_cast<size_t>(cols), Cell{}));
    mc.row = new_row - static_cast<int>(top);
    mc.col = std::clamp(new_col, 0, cols - 1);
    mc.pending_wrap = false;
}

void Screen::resize(int cols, int rows) {
    cols = std::max(1, cols);
    rows = std::max(1, rows);
    if (cols == cols_ && rows == rows_) return;
    // A new width: the main screen's text wrapped again for it. (The alternate
    // screen's program draws itself again when told the size.)
    if (cols != cols_) reflowMain(cols);
    for (std::vector<Line>* screen : {&main_, &alt_}) {
        const bool is_main = screen == &main_;
        const bool shown = is_main != alt_active_;
        // (The cursor kept for a screen not shown: the main screen's saved one, while
        // the alternate's in front; the alternate's own isn't kept.)
        int unused_row = 0;
        int& row = shown ? cur_.row : is_main ? saved_main_.row : unused_row;
        int excess = static_cast<int>(screen->size()) - rows;
        if (excess > 0) {
            // Fewer rows: the lines below the cursor go first, then the top ones (the
            // main screen's into the scrollback), so the cursor's line stays.
            const int below = std::max(0, static_cast<int>(screen->size()) - 1 - row);
            const int from_bottom = std::min(excess, below);
            screen->resize(screen->size() - static_cast<size_t>(from_bottom));
            excess -= from_bottom;
            for (int i = 0; i < excess; ++i) {
                if (is_main) scrollback_.push_back(std::move(screen->front()));
                screen->erase(screen->begin());
            }
            row = std::max(0, row - excess);
        }
        while (static_cast<int>(screen->size()) < rows) {
            // More rows: the main screen takes its lines back from the scrollback.
            if (is_main && !scrollback_.empty()) {
                screen->insert(screen->begin(), std::move(scrollback_.back()));
                scrollback_.pop_back();
                ++row;
            } else {
                screen->push_back(Line(static_cast<size_t>(cols_), Cell{}));
            }
        }
        for (Line& line : *screen) {
            line.resize(static_cast<size_t>(cols), Cell{});
            if (!is_main) mend(line);                 // (a wide character at the new edge; the main one's were wrapped)
        }
    }
    for (Line& line : scrollback_) line.resize(static_cast<size_t>(cols), Cell{});
    while (scrollback_.size() > kMaxScrollback) {
        scrollback_.pop_front();
        ++dropped_;
    }
    cols_ = cols;
    rows_ = rows;
    top_ = 0;
    bottom_ = rows_ - 1;
    tabs_.assign(static_cast<size_t>(cols_), false);
    for (int c = 8; c < cols_; c += 8) tabs_[static_cast<size_t>(c)] = true;
    cur_.row = std::clamp(cur_.row, 0, rows_ - 1);
    cur_.col = std::clamp(cur_.col, 0, cols_ - 1);
    cur_.pending_wrap = false;
    saved_.row = std::clamp(saved_.row, 0, rows_ - 1);
    saved_.col = std::clamp(saved_.col, 0, cols_ - 1);
    touch();
}

void Screen::feed(std::string_view bytes) {
    for (const char ch : bytes) byte(static_cast<uint8_t>(ch));
}

void Screen::byte(uint8_t b) {
    // Strings (OSC, DCS and the like) take everything up to their end.
    if ((b == 0x18 || b == 0x1A) && (state_ == State::Osc || state_ == State::String)) { state_ = State::Ground; return; }   // CAN, SUB: given up
    if (state_ == State::Osc) {
        if (b == 0x07) { oscDispatch(); state_ = State::Ground; }
        else if (b == 0x1B) state_ = State::OscEscape;
        else if (osc_.size() < (osc_.starts_with("52;") ? kMaxOsc52 : 4096)) osc_ += static_cast<char>(b);
        return;
    }
    if (state_ == State::OscEscape) {
        if (b == '\\') { oscDispatch(); state_ = State::Ground; return; }
        oscDispatch();
        state_ = State::Ground;   // (and the ESC starts something new)
        byte(0x1B);
        byte(b);
        return;
    }
    if (state_ == State::String) {
        if (b == 0x1B) state_ = State::StringEscape;
        else if (b == 0x07) state_ = State::Ground;
        return;
    }
    if (state_ == State::StringEscape) {
        // An ESC ends it, whatever comes next: one that was never finished (a program stopped,
        // or a file that's no text) doesn't take everything that's printed after it.
        state_ = State::Ground;
        if (b == '\\') return;
        byte(0x1B);
        byte(b);
        return;
    }
    // Text: UTF-8 decoded in the ground state.
    if (state_ == State::Ground && b >= 0x80) {
        if (utf8_left_ > 0 && (b & 0xC0) == 0x80) {
            utf8_cp_ = (utf8_cp_ << 6) | (b & 0x3F);
            // (Not what UTF-8 has no such bytes for: it would be copied as no text.)
            if (--utf8_left_ == 0) codepoint(utf8_cp_ < utf8_least_ || utf8_cp_ > 0x10FFFF || (utf8_cp_ >= 0xD800 && utf8_cp_ <= 0xDFFF) ? 0xFFFD : utf8_cp_);
            return;
        }
        if (utf8_left_ > 0) codepoint(0xFFFD);   // cut short
        utf8_left_ = 0;
        if ((b & 0xE0) == 0xC0) { utf8_cp_ = b & 0x1F; utf8_left_ = 1; utf8_least_ = 0x80; }
        else if ((b & 0xF0) == 0xE0) { utf8_cp_ = b & 0x0F; utf8_left_ = 2; utf8_least_ = 0x800; }
        else if ((b & 0xF8) == 0xF0) { utf8_cp_ = b & 0x07; utf8_left_ = 3; utf8_least_ = 0x10000; }
        else codepoint(0xFFFD);
        return;
    }
    if (utf8_left_ > 0) {
        utf8_left_ = 0;
        codepoint(0xFFFD);
    }
    // Controls act anywhere (but ESC and CAN/SUB restart).
    if (b < 0x20 && b != 0x1B) {
        if (b == 0x18 || b == 0x1A) { state_ = State::Ground; return; }
        control(b);
        return;
    }
    if (b == 0x1B) {
        state_ = State::Escape;
        intermediates_.clear();
        return;
    }
    switch (state_) {
        case State::Ground:
            if (b == 0x7F) return;
            codepoint(b);
            return;
        case State::Escape:
            if (b == '[') {
                state_ = State::Csi;
                params_.clear();
                sub_.clear();
                next_sub_ = false;
                param_started_ = false;
                intermediates_.clear();
            } else if (b == ']') {
                state_ = State::Osc;
                osc_.clear();
            } else if (b == 'P' || b == 'X' || b == '^' || b == '_') {
                state_ = State::String;   // DCS, SOS, PM, APC: not ours
            } else if (b >= 0x20 && b <= 0x2F) {
                intermediates_ += static_cast<char>(b);
                state_ = State::EscapeIntermediate;
            } else {
                state_ = State::Ground;
                escDispatch(b);
            }
            return;
        case State::EscapeIntermediate:
            if (b >= 0x20 && b <= 0x2F) {
                intermediates_ += static_cast<char>(b);
            } else {
                state_ = State::Ground;
                escDispatch(b);
            }
            return;
        case State::Csi:
            if (b >= '0' && b <= '9') {
                if (!param_started_) { newParam(0); param_started_ = true; }
                int& p = params_.back();
                p = std::min(p * 10 + (b - '0'), 65535);
            } else if (b == ';' || b == ':') {
                if (!param_started_) newParam(-1);   // empty: the default
                param_started_ = false;
                next_sub_ = b == ':';                         // (part of the one before it)
            } else if (b >= 0x3C && b <= 0x3F) {
                intermediates_ += static_cast<char>(b);       // ? > = <
            } else if (b >= 0x20 && b <= 0x2F) {
                intermediates_ += static_cast<char>(b);
            } else if (b >= 0x40 && b <= 0x7E) {
                if (!param_started_ && !params_.empty()) newParam(-1);
                state_ = State::Ground;
                csiDispatch(b);
            } else {
                state_ = State::Ground;
            }
            return;
        default:
            state_ = State::Ground;
            return;
    }
}

int Screen::param(size_t i, int fallback) const {
    return i < params_.size() && params_[i] > 0 ? params_[i] : fallback;
}

void Screen::codepoint(char32_t c) {
    if (cur_.line_drawing && c < 0x80) c = lineDrawing(c);
    print(c);
}

void Screen::print(char32_t c) {
    const int w = charWidth(c);
    std::vector<Line>& screen = lines();
    if (w == 0) {
        // A combining mark joins what came before: a letter in its parts (a file's name from a
        // Mac) is one letter. One that makes none with it isn't shown.
        const int at = cur_.pending_wrap ? cur_.col : cur_.col - 1;
        if (at < 0) return;
        Line& line = screen[static_cast<size_t>(cur_.row)];
        Cell* cell = &line[static_cast<size_t>(at)];
        if (cell->width == 0 && at > 0) --cell;
        if (cell->width == 0) return;
        char32_t whole = syllable(cell->ch, c);
        if (!whole) whole = fbx::shared::marked(cell->ch, c);
        if (whole) {
            cell->ch = last_printed_ = whole;
            touch();
        }
        return;
    }
    if (w > cols_) return;
    last_printed_ = c;
    if (cur_.pending_wrap) {
        if (autowrap_) {
            screen[static_cast<size_t>(cur_.row)].back().wrapped = true;
            cur_.col = 0;
            lineFeed();
        }
        cur_.pending_wrap = false;
    }
    if (w == 2 && cur_.col == cols_ - 1) {
        // No room for both halves: the line wraps first (the last cell stays blank).
        if (autowrap_) {
            Cell& pad = screen[static_cast<size_t>(cur_.row)][static_cast<size_t>(cur_.col)];
            pad = blankCell();
            pad.ch = 0;
            pad.width = 0;   // (nothing: not a space in the text, copied or reflowed)
            pad.wrapped = true;
            cur_.col = 0;
            lineFeed();
        } else {
            return;
        }
    }
    Line& line = screen[static_cast<size_t>(cur_.row)];
    if (insert_) {
        for (int i = 0; i < w; ++i) {
            line.insert(line.begin() + cur_.col, blankCell());
            line.pop_back();
        }
        mend(line);
    }
    // Overwriting half of a wide character leaves the other half blank.
    const auto unpair = [&](int col) {
        if (col < 0 || col >= cols_) return;
        Cell& cell = line[static_cast<size_t>(col)];
        if (cell.width == 0 && col > 0 && line[static_cast<size_t>(col - 1)].width == 2) line[static_cast<size_t>(col - 1)] = blankCell();
        if (cell.width == 2 && col + 1 < cols_) line[static_cast<size_t>(col + 1)] = blankCell();
    };
    unpair(cur_.col);
    if (w == 2) unpair(cur_.col + 1);
    Cell& cell = line[static_cast<size_t>(cur_.col)];
    cell.ch = c;
    cell.width = static_cast<uint8_t>(w);
    cell.wrapped = false;
    cell.link = cur_link_;
    cell.style = cur_.style;
    if (w == 2) {
        Cell& rest = line[static_cast<size_t>(cur_.col + 1)];
        rest.ch = 0;
        rest.width = 0;
        rest.wrapped = false;
        rest.link = cur_link_;
        rest.style = cur_.style;
    }
    if (cur_.col + w >= cols_) {
        cur_.col = cols_ - 1;
        cur_.pending_wrap = true;
    } else {
        cur_.col += w;
    }
    touch();
}

void Screen::control(uint8_t b) {
    switch (b) {
        case 0x07: bell_ = true; break;
        case 0x08:
            if (cur_.pending_wrap) cur_.pending_wrap = false;
            else if (cur_.col > 0) --cur_.col;
            break;
        case 0x09: {
            int c = cur_.col + 1;
            while (c < cols_ - 1 && !tabs_[static_cast<size_t>(c)]) ++c;
            cur_.col = std::min(c, cols_ - 1);
            cur_.pending_wrap = false;
            break;
        }
        case 0x0A: case 0x0B: case 0x0C: lineFeed(); break;
        case 0x0D: carriageReturn(); break;
        case 0x0E: case 0x0F: break;   // SO/SI: G1 isn't used
        default: break;
    }
    touch();
}

void Screen::lineFeed() {
    cur_.pending_wrap = false;
    if (cur_.row == bottom_) scrollUp(top_, bottom_, 1);
    else if (cur_.row < rows_ - 1) ++cur_.row;
}

void Screen::reverseIndex() {
    cur_.pending_wrap = false;
    if (cur_.row == top_) scrollDown(top_, bottom_, 1);
    else if (cur_.row > 0) --cur_.row;
}

void Screen::scrollUp(int top, int bottom, int n) {
    std::vector<Line>& screen = lines();
    n = std::clamp(n, 0, bottom - top + 1);
    for (int i = 0; i < n; ++i) {
        // Off the top of the whole main screen: into the scrollback.
        if (!alt_active_ && top == 0) {
            scrollback_.push_back(std::move(screen[static_cast<size_t>(top)]));
            if (scrollback_.size() > kMaxScrollback) {
                scrollback_.pop_front();
                ++dropped_;
            }
        }
        screen.erase(screen.begin() + top);
        screen.insert(screen.begin() + bottom, blankLine());
    }
    touch();
}

void Screen::scrollDown(int top, int bottom, int n) {
    std::vector<Line>& screen = lines();
    n = std::clamp(n, 0, bottom - top + 1);
    for (int i = 0; i < n; ++i) {
        screen.erase(screen.begin() + bottom);
        screen.insert(screen.begin() + top, blankLine());
    }
    touch();
}

// After cells moved along a line: half of a wide character that was cut in two is blank.
void Screen::mend(Line& line) {
    for (size_t i = 0; i < line.size(); ++i) {
        const bool last = i + 1 == line.size();
        if (!last) line[i].wrapped = false;
        const bool alone = line[i].width == 2 ? last || line[i + 1].width != 0
                                              : line[i].width == 0 && !(i > 0 && line[i - 1].width == 2) && !(last && line[i].wrapped);
        if (!alone) continue;
        Cell blank;
        blank.style.bg = line[i].style.bg;
        blank.wrapped = line[i].wrapped;
        line[i] = blank;
    }
}

void Screen::eraseCells(int row, int from, int to) {
    Line& line = lines()[static_cast<size_t>(row)];
    from = std::clamp(from, 0, cols_);
    to = std::clamp(to, 0, cols_);
    // A wide character cut in two goes whole. (Where one didn't fit at a line's end there's
    // a cell of no width as well: that's no half, and the one before it stays.)
    const auto second = [&line](int c) { return line[static_cast<size_t>(c)].width == 0 && line[static_cast<size_t>(c - 1)].width == 2; };
    if (from > 0 && from < cols_ && second(from)) --from;
    if (to < cols_ && to > 0 && second(to)) ++to;
    for (int c = from; c < to; ++c) line[static_cast<size_t>(c)] = blankCell();
    touch();
}

void Screen::moveTo(int row, int col) {
    const int lo = origin_ ? top_ : 0, hi = origin_ ? bottom_ : rows_ - 1;
    cur_.row = std::clamp(row + (origin_ ? top_ : 0), lo, hi);
    cur_.col = std::clamp(col, 0, cols_ - 1);
    cur_.pending_wrap = false;
    touch();
}

void Screen::restoreCursor() {
    cur_ = saved_;
    cur_.row = std::clamp(cur_.row, 0, rows_ - 1);
    cur_.col = std::clamp(cur_.col, 0, cols_ - 1);
    touch();
}

void Screen::switchAlt(bool on, bool save_cursor, bool clear) {
    if (on == alt_active_) {
        if (on && clear) for (Line& line : alt_) line = blankLine();
        return;
    }
    if (on) {
        saved_main_ = cur_;                 // (where the main screen is laid out anew from, too)
        alt_active_ = true;
        if (clear) for (Line& line : alt_) line = blankLine();
    } else {
        alt_active_ = false;
        if (save_cursor) {
            cur_ = saved_main_;
            cur_.row = std::clamp(cur_.row, 0, rows_ - 1);
            cur_.col = std::clamp(cur_.col, 0, cols_ - 1);
        }
    }
    top_ = 0;
    bottom_ = rows_ - 1;
    touch();
}

void Screen::setMode(int mode, bool priv, bool on) {
    if (!priv) {
        if (mode == 4) insert_ = on;
        return;
    }
    switch (mode) {
        case 1: app_cursor_ = on; break;
        case 6: origin_ = on; moveTo(0, 0); break;
        case 7: autowrap_ = on; break;
        case 25: cursor_visible_ = on; touch(); break;
        case 47: case 1047: switchAlt(on, false, mode == 1047 && on); break;
        case 1048: if (on) saveCursor(); else restoreCursor(); break;
        case 1049: switchAlt(on, true, true); break;
        case 1000: case 1002: case 1003: mouse_mode_ = on ? mode : 0; break;
        case 1006: mouse_sgr_ = on; break;
        case 1004: focus_events_ = on; break;
        case 2004: bracketed_paste_ = on; break;
        default: break;   // 12 (blink), 2026 (synchronized output), ...: nothing to do
    }
}

void Screen::escDispatch(uint8_t final) {
    if (!intermediates_.empty()) {
        // ESC ( 0 / ESC ( B: G0 is line drawing / ASCII. ESC # 8: fill with E.
        if (intermediates_[0] == '(') cur_.line_drawing = final == '0';
        else if (intermediates_ == "#" && final == '8')
            for (Line& line : lines())
                for (Cell& c : line) c = Cell{U'E', 1, false, 0, Style{}};
        touch();
        return;
    }
    switch (final) {
        case '7': saveCursor(); break;
        case '8': restoreCursor(); break;
        case 'D': lineFeed(); break;
        case 'E': carriageReturn(); lineFeed(); break;
        case 'H': tabs_[static_cast<size_t>(cur_.col)] = true; break;
        case 'M': reverseIndex(); break;
        case 'c': {   // full reset
            // (What was shown is gone, but the numbers of its lines aren't used again: a
            // selection would be of other text.)
            const uint64_t gone = dropped_ + scrollback_.size() + main_.size(), version = version_;
            *this = Screen(cols_, rows_);
            dropped_ = gone;
            version_ = version;
            touch();
            break;
        }
        default: break;   // = > (keypad modes) and the rest
    }
    touch();
}

void Screen::csiDispatch(uint8_t final) {
    const bool priv = intermediates_.find('?') != std::string::npos;
    const bool gt = intermediates_.find('>') != std::string::npos;
    const int n = param(0, 1);
    std::vector<Line>& screen = lines();
    switch (final) {
        case '@': {   // ICH
            Line& line = screen[static_cast<size_t>(cur_.row)];
            const int k = std::min(n, cols_ - cur_.col);
            line.insert(line.begin() + cur_.col, static_cast<size_t>(k), blankCell());
            line.resize(static_cast<size_t>(cols_));
            mend(line);
            touch();
            break;
        }
        case 'A': cur_.row = std::max(cur_.row >= top_ ? top_ : 0, cur_.row - n); cur_.pending_wrap = false; touch(); break;
        case 'B': cur_.row = std::min(cur_.row <= bottom_ ? bottom_ : rows_ - 1, cur_.row + n); cur_.pending_wrap = false; touch(); break;
        case 'C': cur_.col = std::min(cols_ - 1, cur_.col + n); cur_.pending_wrap = false; touch(); break;
        case 'D': cur_.col = std::max(0, std::min(cur_.col, cols_ - 1) - n); cur_.pending_wrap = false; touch(); break;
        case 'E': cur_.row = std::min(rows_ - 1, cur_.row + n); cur_.col = 0; cur_.pending_wrap = false; touch(); break;
        case 'F': cur_.row = std::max(0, cur_.row - n); cur_.col = 0; cur_.pending_wrap = false; touch(); break;
        case 'G': case '`': cur_.col = std::clamp(n - 1, 0, cols_ - 1); cur_.pending_wrap = false; touch(); break;
        case 'H': case 'f': moveTo(param(0, 1) - 1, param(1, 1) - 1); break;
        case 'I': for (int i = 0; i < std::min(n, cols_); ++i) control(0x09); break;
        case 'J': {
            const int mode = param(0, 0);
            if (mode == 0) {
                eraseCells(cur_.row, cur_.col, cols_);
                for (int r = cur_.row + 1; r < rows_; ++r) eraseCells(r, 0, cols_);
            } else if (mode == 1) {
                for (int r = 0; r < cur_.row; ++r) eraseCells(r, 0, cols_);
                eraseCells(cur_.row, 0, cur_.col + 1);
            } else if (mode == 2) {
                for (int r = 0; r < rows_; ++r) eraseCells(r, 0, cols_);
            } else if (mode == 3) {
                dropped_ += scrollback_.size();   // (a line's place in everything shown stays)
                scrollback_.clear();
                touch();
            }
            break;
        }
        case 'K': {
            const int mode = param(0, 0);
            if (mode == 0) eraseCells(cur_.row, cur_.col, cols_);
            else if (mode == 1) eraseCells(cur_.row, 0, cur_.col + 1);
            else if (mode == 2) eraseCells(cur_.row, 0, cols_);
            break;
        }
        case 'L':   // IL
            if (cur_.row >= top_ && cur_.row <= bottom_) { scrollDown(cur_.row, bottom_, n); carriageReturn(); }
            break;
        case 'M':   // DL
            if (cur_.row >= top_ && cur_.row <= bottom_) {
                std::vector<Line>& s = lines();
                const int k = std::clamp(n, 0, bottom_ - cur_.row + 1);
                for (int i = 0; i < k; ++i) {
                    s.erase(s.begin() + cur_.row);
                    s.insert(s.begin() + bottom_, blankLine());
                }
                carriageReturn();
                touch();
            }
            break;
        case 'P': {   // DCH
            Line& line = screen[static_cast<size_t>(cur_.row)];
            const int k = std::min(n, cols_ - cur_.col);
            line.erase(line.begin() + cur_.col, line.begin() + cur_.col + k);
            line.resize(static_cast<size_t>(cols_), blankCell());
            mend(line);
            touch();
            break;
        }
        case 'S': if (!priv) scrollUp(top_, bottom_, n); break;
        case 'T': if (intermediates_.empty()) scrollDown(top_, bottom_, n); break;
        case 'X': eraseCells(cur_.row, cur_.col, cur_.col + n); break;
        case 'Z': {   // CBT
            for (int i = 0; i < n && cur_.col > 0; ++i) {
                --cur_.col;
                while (cur_.col > 0 && !tabs_[static_cast<size_t>(cur_.col)]) --cur_.col;
            }
            touch();
            break;
        }
        case 'b':   // REP (a line at most, as it's for: a few bytes that ask for 65535, over and over, stopped the window)
            if (last_printed_)
                for (int i = 0, most = std::min(n, cols_); i < most; ++i) print(last_printed_);
            break;
        case 'c':
            if (gt) replies_ += "\x1b[>1;10;0c";        // DA2: a VT220-ish xterm
            else if (param(0, 0) == 0) replies_ += "\x1b[?62;22c";   // DA1: VT220, ANSI colour
            break;
        case 'd': cur_.row = std::clamp(n - 1, 0, rows_ - 1); cur_.pending_wrap = false; touch(); break;   // VPA
        case 'g':   // TBC
            if (param(0, 0) == 0) tabs_[static_cast<size_t>(std::min(cur_.col, cols_ - 1))] = false;
            else if (param(0, 0) == 3) std::fill(tabs_.begin(), tabs_.end(), false);
            break;
        case 'h': case 'l':
            for (size_t i = 0; i < std::max<size_t>(params_.size(), 1); ++i)
                setMode(i < params_.size() ? params_[i] : 0, priv, final == 'h');
            break;
        case 'm':
            if (intermediates_.empty()) sgr();   // (CSI > ... m sets key modifier options, CSI ? ... m asks for them)
            break;
        case 'n':
            if (param(0, 0) == 5) replies_ += "\x1b[0n";
            else if (param(0, 0) == 6) {
                char b[32];
                std::snprintf(b, sizeof b, "\x1b[%d;%dR", cur_.row + 1 - (origin_ ? top_ : 0), std::min(cur_.col, cols_ - 1) + 1);
                replies_ += b;
            }
            break;
        case 'q':
            if (gt) replies_ += "\x1bP>|FreeBSD-X Terminal\x1b\\";   // XTVERSION
            break;   // (CSI SP q, the cursor shape, is the view's to ignore)
        case 'r':   // DECSTBM
            if (!priv) {
                const int t = param(0, 1) - 1, b = std::min(param(1, rows_), rows_) - 1;   // ("1;999": to the end)
                if (t < b) {
                    top_ = t;
                    bottom_ = b;
                    moveTo(0, 0);
                }
            }
            break;
        case 's': if (intermediates_.empty()) saveCursor(); break;
        case 'u':
            if (priv) replies_ += "\x1b[?0u";   // the kitty keyboard query: no flags, legacy keys
            else if (intermediates_.empty()) restoreCursor();
            break;
        case 't': break;   // window ops: not ours
        default: break;
    }
}

void Screen::sgr() {
    if (params_.empty()) {
        cur_.style = Style{};
        return;
    }
    Style& s = cur_.style;
    for (size_t i = 0; i < params_.size(); ++i) {
        const int p = std::max(0, params_[i]);
        // What follows it after ':' is its own: "4:3" is a curly underline, not one and italic.
        size_t own = 0;
        while (i + own + 1 < params_.size() && sub_[i + own + 1]) ++own;
        // 38/48/58 take a colour: ;5;n or ;2;r;g;b (also with ':' and a colour space).
        if (p == 38 || p == 48 || p == 58) {
            Color c;
            const size_t first = i;
            const int kind = i + 1 < params_.size() ? params_[i + 1] : -1;
            if (kind == 5 && i + 2 < params_.size()) {
                c = Color::indexed(static_cast<uint8_t>(std::clamp(params_[i + 2], 0, 255)));
                i += 2;
            } else if (kind == 2 && i + 4 < params_.size()) {
                // With ':' there's a colour-space id before r:g:b, mostly an empty one.
                size_t at = i + 2;
                if (own >= 5) ++at;
                c = Color::rgb(static_cast<uint8_t>(std::clamp(params_[at], 0, 255)), static_cast<uint8_t>(std::clamp(params_[at + 1], 0, 255)),
                               static_cast<uint8_t>(std::clamp(params_[at + 2], 0, 255)));
                i = at + 2;
            } else if (own) {                                  // (a kind that isn't known)
                i += own;
                continue;
            } else {
                break;
            }
            if (own) i = first + own;
            if (p == 38) s.fg = c;
            else if (p == 48) s.bg = c;
            continue;
        }
        if (own) {
            const bool none = p == 4 && params_[i + 1] == 0;   // "4:0": no underline
            i += own;
            if (none) s.attrs &= static_cast<uint16_t>(~kUnderline);
            else if (p == 4) s.attrs |= kUnderline;
            continue;
        }
        switch (p) {
            case 0: s = Style{}; break;
            case 1: s.attrs |= kBold; break;
            case 2: s.attrs |= kDim; break;
            case 3: s.attrs |= kItalic; break;
            case 4: s.attrs |= kUnderline; break;
            case 5: case 6: s.attrs |= kBlink; break;
            case 7: s.attrs |= kInverse; break;
            case 8: s.attrs |= kHidden; break;
            case 9: s.attrs |= kStrike; break;
            case 21: s.attrs |= kUnderline; break;
            case 22: s.attrs &= static_cast<uint16_t>(~(kBold | kDim)); break;
            case 23: s.attrs &= static_cast<uint16_t>(~kItalic); break;
            case 24: s.attrs &= static_cast<uint16_t>(~kUnderline); break;
            case 25: s.attrs &= static_cast<uint16_t>(~kBlink); break;
            case 27: s.attrs &= static_cast<uint16_t>(~kInverse); break;
            case 28: s.attrs &= static_cast<uint16_t>(~kHidden); break;
            case 29: s.attrs &= static_cast<uint16_t>(~kStrike); break;
            case 39: s.fg = Color{}; break;
            case 49: s.bg = Color{}; break;
            default:
                if (p >= 30 && p <= 37) s.fg = Color::indexed(static_cast<uint8_t>(p - 30));
                else if (p >= 40 && p <= 47) s.bg = Color::indexed(static_cast<uint8_t>(p - 40));
                else if (p >= 90 && p <= 97) s.fg = Color::indexed(static_cast<uint8_t>(p - 90 + 8));
                else if (p >= 100 && p <= 107) s.bg = Color::indexed(static_cast<uint8_t>(p - 100 + 8));
                break;
        }
    }
}

const std::string& Screen::link(uint16_t n) const {
    static const std::string none;
    return n > 0 && n <= links_.size() ? links_[n - 1] : none;
}

namespace {
std::string base64Decode(const std::string& in) {
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (const char ch : in) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+' || ch == '-') v = 62;
        else if (ch == '/' || ch == '_') v = 63;
        else continue;   // '=' and anything else
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((acc >> bits) & 0xff);
        }
    }
    return out;
}
}  // namespace

void Screen::oscDispatch() {
    const size_t semi = osc_.find(';');
    const std::string code = osc_.substr(0, semi);
    const std::string rest = semi == std::string::npos ? std::string() : osc_.substr(semi + 1);
    if (code == "0" || code == "2") {
        title_ = rest;
        touch();
    } else if (code == "52") {
        // "52;<which>;<base64>": set the clipboard ("?" asks for it: not answered).
        const size_t semi2 = rest.find(';');
        const std::string data = semi2 == std::string::npos ? std::string() : rest.substr(semi2 + 1);
        if (!data.empty() && data != "?") clipboard_ = base64Decode(data);
    } else if (code == "8") {
        // "8;<params>;<uri>": what's printed next links there; an empty uri ends it.
        const size_t semi2 = rest.find(';');
        const std::string uri = semi2 == std::string::npos ? std::string() : rest.substr(semi2 + 1);
        if (uri.empty() || uri.size() > 8192) {
            cur_link_ = 0;
        } else if (!links_.empty() && links_.back() == uri) {
            cur_link_ = static_cast<uint16_t>(links_.size());
        } else {
            if (links_.size() >= 65535) {                 // begun again: the old ones point nowhere, not at the new addresses
                links_.clear();
                const auto none = [](Line& line) { for (Cell& c : line) c.link = 0; };
                std::for_each(scrollback_.begin(), scrollback_.end(), none);
                std::for_each(main_.begin(), main_.end(), none);
                std::for_each(alt_.begin(), alt_.end(), none);
            }
            links_.push_back(uri);
            cur_link_ = static_cast<uint16_t>(links_.size());
        }
    } else if ((code == "10" || code == "11") && rest == "?") {
        // The default colours, asked for to tell a dark background from a light one.
        replies_ += code == "10" ? "\x1b]10;rgb:e6e6/e6e6/e6e6\x1b\\" : "\x1b]11;rgb:1414/1414/1717\x1b\\";
    }
    osc_.clear();
}

const Line* Screen::absoluteLine(uint64_t n) const {
    if (n < dropped_) return nullptr;
    n -= dropped_;
    if (!alt_active_ && n < scrollback_.size()) return &scrollback_[static_cast<size_t>(n)];
    if (!alt_active_) n -= scrollback_.size();
    else if (n < scrollback_.size()) return nullptr;   // (the alternate screen has none)
    else n -= scrollback_.size();
    return n < lines().size() ? &lines()[static_cast<size_t>(n)] : nullptr;
}

std::vector<Screen::Match> Screen::findAll(std::string_view query) const {
    const auto fold = [](char32_t c) { return fbx::shared::lowerCase(c); };
    std::u32string q;
    for (size_t i = 0; i < query.size();) {
        const auto b = static_cast<unsigned char>(query[i]);
        const size_t len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
        char32_t c = len == 1 ? b : len == 2 ? (b & 0x1F) : len == 3 ? (b & 0x0F) : (b & 0x07);
        for (size_t k = 1; k < len && i + k < query.size(); ++k) c = (c << 6) | (static_cast<unsigned char>(query[i + k]) & 0x3F);
        q.push_back(fold(c));
        i += len;
    }
    std::vector<Match> out;
    if (q.empty()) return out;
    struct At {
        uint64_t row;
        int col, end_col;
    };
    std::u32string text;
    std::vector<At> at;
    const auto scan = [&] {
        for (size_t i = 0; i + q.size() <= text.size() && out.size() < kMaxMatches; ++i)
            if (std::equal(q.begin(), q.end(), text.begin() + static_cast<long>(i))) {
                const At& a = at[i];
                const At& z = at[i + q.size() - 1];
                out.push_back({a.row, a.col, z.row, z.end_col});
                i += q.size() - 1;
            }
        text.clear();
        at.clear();
    };
    const uint64_t first = dropped_ + (alt_active_ ? scrollback_.size() : 0);
    const uint64_t end = dropped_ + scrollback_.size() + lines().size();
    for (uint64_t n = first; n < end && out.size() < kMaxMatches; ++n) {
        const Line* line = absoluteLine(n);
        if (!line) continue;
        for (int c = 0; c < static_cast<int>(line->size()); ++c) {
            const Cell& cell = (*line)[static_cast<size_t>(c)];
            if (cell.width == 0) continue;
            text.push_back(fold(cell.ch));
            at.push_back({n, c, c + cell.width - 1});
        }
        if (line->empty() || !line->back().wrapped) scan();
    }
    scan();
    return out;
}

std::string Screen::textBetween(uint64_t first, int first_col, uint64_t last, int last_col) const {
    std::string out;
    for (uint64_t n = first; n <= last; ++n) {
        const Line* line = absoluteLine(n);
        std::string text;
        if (line) {
            const int from = n == first ? std::max(0, first_col) : 0;
            const int to = n == last ? std::min(last_col, static_cast<int>(line->size()) - 1) : static_cast<int>(line->size()) - 1;
            for (int c = from; c <= to; ++c) {
                const Cell& cell = (*line)[static_cast<size_t>(c)];
                if (cell.width != 0) appendUtf8(text, cell.ch);
            }
        }
        const bool wrapped = line && !line->empty() && line->back().wrapped;
        if (!wrapped || n == last)
            while (!text.empty() && text.back() == ' ') text.pop_back();
        out += text;
        if (n != last && !wrapped) out += '\n';
    }
    return out;
}

std::string Screen::lineText(int row) const {
    std::string out;
    for (const Cell& c : line(row))
        if (c.width != 0) appendUtf8(out, c.ch);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string Screen::text() const {
    std::string out;
    for (int r = 0; r < rows_; ++r) {
        out += lineText(r);
        out += '\n';
    }
    while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n') out.pop_back();
    return out;
}

}  // namespace fbx::term

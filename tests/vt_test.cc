// Tests for the terminal emulator (src/vt.h): what programs print, as a screen.

#include "../src/vt.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

using fbx::term::Color;
using fbx::term::Screen;

TEST(Vt, PrintsWrapsAndScrolls) {
    Screen s(5, 3);
    s.feed("hello world\r\nab");
    EXPECT_EQ(s.text(), " worl\nd\nab\n");   // the last 3 of its 4 lines
    EXPECT_EQ(s.scrollback().front()[0].ch, U'h');
    EXPECT_EQ(s.scrollback().size(), 1u);
    EXPECT_EQ(s.cursorRow(), 2);
    EXPECT_EQ(s.cursorCol(), 2);
}

TEST(Vt, PendingWrapAtTheEdge) {
    Screen s(3, 2);
    s.feed("abc");
    EXPECT_EQ(s.cursorRow(), 0);   // not wrapped until the next character
    s.feed("\r\nx");
    EXPECT_EQ(s.text(), "abc\nx\n");
}

TEST(Vt, CursorMovesAndErases) {
    Screen s(10, 3);
    s.feed("0123456789\x1b[2;3Hab\x1b[1;5H\x1b[K\x1b[3;1Hxyz\x1b[1D\x1b[1P");
    EXPECT_EQ(s.lineText(0), "0123");
    EXPECT_EQ(s.lineText(1), "  ab");
    EXPECT_EQ(s.lineText(2), "xy");
    s.feed("\x1b[2J");
    EXPECT_EQ(s.text(), "\n");
}

TEST(Vt, ColoursAndAttributes) {
    Screen s(10, 1);
    s.feed("\x1b[1;31mA\x1b[38;5;200mB\x1b[38;2;10;20;30;48;5;4mC\x1b[0mD");
    const auto& l = s.line(0);
    EXPECT_EQ(l[0].style.fg, Color::indexed(1));
    EXPECT_TRUE(l[0].style.attrs & fbx::term::kBold);
    EXPECT_EQ(l[1].style.fg, Color::indexed(200));
    EXPECT_EQ(l[2].style.fg, Color::rgb(10, 20, 30));
    EXPECT_EQ(l[2].style.bg, Color::indexed(4));
    EXPECT_EQ(l[3].style, fbx::term::Style{});
    s.feed("\r\x1b[38:2::1:2:3mE");
    EXPECT_EQ(s.line(0)[0].style.fg, Color::rgb(1, 2, 3));
}

TEST(Vt, WideCharactersTakeTwoCells) {
    Screen s(5, 2);
    s.feed("a한글");
    EXPECT_EQ(s.line(0)[1].width, 2);
    EXPECT_EQ(s.line(0)[2].width, 0);
    EXPECT_EQ(s.line(0)[3].ch, U'글');
    EXPECT_EQ(s.lineText(0), "a한글");
    // No room for a wide one at the last column: it goes to the next line.
    Screen t(4, 2);
    t.feed("abc한");
    EXPECT_EQ(t.lineText(0), "abc");
    EXPECT_EQ(t.lineText(1), "한");
    // Overwriting half of one clears the other half.
    s.feed("\x1b[1;3Hx");
    EXPECT_EQ(s.lineText(0), "a x글");
}

TEST(Vt, AlternateScreenKeepsTheMainOne) {
    Screen s(10, 3);
    s.feed("shell$ ls\r\n");
    s.feed("\x1b[?1049h\x1b[Hfull screen");
    EXPECT_TRUE(s.altScreen());
    EXPECT_EQ(s.lineText(0), "full scree");
    s.feed("\x1b[?1049l");
    EXPECT_FALSE(s.altScreen());
    EXPECT_EQ(s.lineText(0), "shell$ ls");
    EXPECT_EQ(s.cursorRow(), 1);
}

TEST(Vt, ScrollRegionsAndLineEdits) {
    Screen s(5, 5);
    s.feed("1\r\n2\r\n3\r\n4\r\n5");
    s.feed("\x1b[2;4r\x1b[4;1H\n");   // scroll lines 2-4 only
    EXPECT_EQ(s.text(), "1\n3\n4\n\n5\n");
    s.feed("\x1b[r\x1b[2;1H\x1b[L");    // insert a line at 2
    EXPECT_EQ(s.text(), "1\n\n3\n4\n");   // (blank lines at the end left out)
    s.feed("\x1b[1;1H\x1b[2M");          // delete two at 1
    EXPECT_EQ(s.text(), "3\n4\n");
}

TEST(Vt, AnswersQueries) {
    Screen s(80, 24);
    s.feed("\x1b[5;10H\x1b[6n\x1b[c\x1b[>c\x1b]11;?\x07\x1b[?u");
    EXPECT_EQ(s.takeReplies(), "\x1b[5;10R\x1b[?62;22c\x1b[>1;10;0c\x1b]11;rgb:1414/1414/1717\x1b\\\x1b[?0u");
    EXPECT_EQ(s.takeReplies(), "");
}

TEST(Vt, ModesTheKeyboardSideNeeds) {
    Screen s(10, 2);
    s.feed("\x1b[?1h\x1b[?2004h\x1b[?1000;1006h\x1b[?25l");
    EXPECT_TRUE(s.appCursorKeys());
    EXPECT_TRUE(s.bracketedPaste());
    EXPECT_EQ(s.mouseMode(), 1000);
    EXPECT_TRUE(s.mouseSgr());
    EXPECT_FALSE(s.cursorVisible());
    s.feed("\x1b[?2004l\x1b[?25h");
    EXPECT_FALSE(s.bracketedPaste());
    EXPECT_TRUE(s.cursorVisible());
}

TEST(Vt, SplitSequencesAndUtf8) {
    Screen s(10, 1);
    const std::string all = "\x1b[31m한\x1b]0;title\x1b\\z";
    for (char c : all) s.feed(std::string_view(&c, 1));   // a byte at a time
    EXPECT_EQ(s.lineText(0), "한z");
    EXPECT_EQ(s.title(), "title");
    EXPECT_EQ(s.line(0)[0].style.fg, Color::indexed(1));
}

TEST(Vt, LineDrawingAndTabs) {
    Screen s(20, 1);
    s.feed("\x1b(0lqk\x1b(B\tx");
    EXPECT_EQ(s.lineText(0), "┌─┐     x");
}

TEST(Vt, ResizeKeepsTheCursorLine) {
    Screen s(10, 4);
    s.feed("a\r\nb\r\nc\r\nd");
    s.resize(10, 2);
    EXPECT_EQ(s.text(), "c\nd\n");
    EXPECT_EQ(s.cursorRow(), 1);
    EXPECT_EQ(s.scrollback().size(), 2u);
    s.resize(10, 4);   // back from the scrollback
    EXPECT_EQ(s.text(), "a\nb\nc\nd\n");
    s.resize(4, 4);
    EXPECT_EQ(s.cols(), 4);
    EXPECT_EQ(s.line(0).size(), 4u);
}

TEST(Vt, TextBetweenForSelections) {
    Screen s(10, 2);
    s.feed("one\r\ntwo 한글\r\nthree");   // "one" scrolls off into the scrollback
    ASSERT_EQ(s.scrollback().size(), 1u);
    EXPECT_EQ(s.textBetween(0, 0, 2, 9), "one\ntwo 한글\nthree");
    EXPECT_EQ(s.textBetween(1, 4, 1, 7), "한글");
    EXPECT_EQ(s.textBetween(0, 1, 1, 1), "ne\ntw");
    EXPECT_EQ(s.absoluteLine(5), nullptr);
}

// A line the program wrote that wrapped is copied as one line.
TEST(Vt, WrappedLinesCopyAsOne) {
    Screen s(5, 3);
    s.feed("abcdefgh\r\nxy");
    EXPECT_TRUE(s.line(0).back().wrapped);
    EXPECT_FALSE(s.line(1).back().wrapped);
    EXPECT_EQ(s.textBetween(0, 0, 2, 4), "abcdefgh\nxy");
    s.feed("\x1b[1;1H\x1b[2K");   // erasing it ends that
    EXPECT_FALSE(s.line(0).back().wrapped);
}

// OSC 52 puts text on the clipboard; asking for it isn't answered.
TEST(Vt, Osc52SetsTheClipboard) {
    Screen s(20, 2);
    s.feed("\x1b]52;c;aGVsbG8g7ZWc6riA\x07");   // "hello 한글"
    EXPECT_EQ(s.takeClipboard(), "hello 한글");
    EXPECT_EQ(s.takeClipboard(), "");
    s.feed("\x1b]52;c;?\x07");
    EXPECT_EQ(s.takeClipboard(), "");
    EXPECT_EQ(s.takeReplies(), "");
}

// OSC 8: the cells printed inside know their address.
TEST(Vt, Osc8Hyperlinks) {
    Screen s(20, 2);
    s.feed("a\x1b]8;;https://x.test/p\x1b\\link\x1b]8;;\x1b\\b");
    EXPECT_EQ(s.lineText(0), "alinkb");
    EXPECT_EQ(s.line(0)[0].link, 0);
    EXPECT_EQ(s.link(s.line(0)[1].link), "https://x.test/p");
    EXPECT_EQ(s.link(s.line(0)[4].link), "https://x.test/p");
    EXPECT_EQ(s.line(0)[5].link, 0);
}

// A new width wraps the main screen's lines again; the cursor stays on its character.
TEST(Vt, ReflowsOnAWidthChange) {
    Screen s(10, 3);
    s.feed("abcdefghijKLM");             // wraps after j
    s.resize(20, 3);
    EXPECT_EQ(s.lineText(0), "abcdefghijKLM");
    EXPECT_EQ(s.cursorRow(), 0);
    EXPECT_EQ(s.cursorCol(), 13);
    s.resize(5, 3);
    EXPECT_EQ(s.lineText(0), "abcde");
    EXPECT_EQ(s.lineText(1), "fghij");
    EXPECT_EQ(s.lineText(2), "KLM");
    EXPECT_EQ(s.cursorRow(), 2);
    EXPECT_EQ(s.cursorCol(), 3);
}

TEST(Vt, ReflowKeepsAPromptsSpaceAndPushesIntoTheScrollback) {
    Screen s(20, 2);
    s.feed("first line\r\nosx% ");
    s.resize(4, 2);                      // "first line" takes 3 rows, the prompt 2
    EXPECT_EQ(s.lineText(0), "osx%");
    EXPECT_EQ(s.cursorRow(), 1);
    EXPECT_EQ(s.cursorCol(), 1);         // after the prompt's space, wrapped onto row 1
    EXPECT_EQ(s.scrollback().size(), 3u);
    EXPECT_EQ(s.textBetween(0, 0, 2, 3), "first line");
}

TEST(Vt, ReflowLeavesNoSpaceWhereAWideCharacterWrapped) {
    Screen s(6, 2);
    s.feed("abcde한");                   // 한 doesn't fit in the last cell: wraps early
    EXPECT_EQ(s.textBetween(0, 0, 1, 5), "abcde한");
    s.resize(8, 2);
    EXPECT_EQ(s.lineText(0), "abcde한");
}

// A random stream mustn't crash it or leave the cursor off the screen.
TEST(Find, CapitalsOutsideEnglishToo) {
    Screen s(5, 40);
    s.feed("CAF\u00C9 \u041E\u0422\u0427\u0401\u0422");
    EXPECT_EQ(1u, s.findAll("caf\u00E9").size());
    EXPECT_EQ(1u, s.findAll("\u043E\u0442\u0447\u0451\u0442").size());
}

// Find: across a wrap, case ignored, a wide character's two cells.
TEST(Vt, FindsAcrossWrapsIgnoringCase) {
    Screen s(5, 3);
    s.feed("abcHEllo\r\nhello");      // "abcHE" wraps into "llo"
    const auto m = s.findAll("hello");
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(m[0].first, 0u);
    EXPECT_EQ(m[0].first_col, 3);
    EXPECT_EQ(m[0].last, 1u);
    EXPECT_EQ(m[0].last_col, 2);
    EXPECT_EQ(m[1].first, 2u);
    EXPECT_EQ(m[1].first_col, 0);
    EXPECT_EQ(m[1].last_col, 4);
    EXPECT_TRUE(s.findAll("xyz").empty());
    EXPECT_TRUE(s.findAll("").empty());
}

TEST(Vt, FindsWideCharactersAndScrollback) {
    Screen s(8, 2);
    s.feed("x한글y\r\none\r\ntwo");     // the first line goes into the scrollback
    const auto m = s.findAll("한글");
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m[0].first, 0u);
    EXPECT_EQ(m[0].first_col, 1);
    EXPECT_EQ(m[0].last_col, 4);
    EXPECT_EQ(s.textBetween(m[0].first, m[0].first_col, m[0].last, m[0].last_col), "한글");
}

TEST(Vt, KoreanWrittenInItsPartsIsWholeLetters) {
    Screen s(4, 2);
    s.feed("\u1112\u1161\u11ab\u1100\u1173\u11af");   // 한글, as a Mac names a file
    EXPECT_EQ(s.lineText(0), "한글");
    EXPECT_EQ(s.cursorRow(), 0);
    s.feed("\r\ne\u0301\u1161x\u11ab");                 // (what has nothing to join: as before)
    EXPECT_EQ(s.lineText(1), "éx");
    s.feed("\x1b[2;1H\u1161한\u11ab");
    EXPECT_EQ(s.lineText(1), "한");
}

TEST(Vt, ALetterAndItsMarksAreOne) {
    Screen s(12, 3);
    s.feed("cafe\u0301 Vie\u0323\u0302t");             // as a Mac names a file
    EXPECT_EQ(s.lineText(0), "café Việt");
    EXPECT_EQ(s.cursorCol(), 9);
    s.feed("\r\n\u304b\u3099\u30cf\u309a\u3099x");        // (a second one that goes with nothing isn't shown)
    EXPECT_EQ(s.lineText(1), "がパx");
    EXPECT_EQ(s.cursorCol(), 5);
    s.feed("\x1b[3;12He\u0301");                       // the last cell, with the wrap still to come
    EXPECT_EQ(s.line(2).back().ch, U'é');
    EXPECT_EQ(s.cursorRow(), 2);
    s.feed("\x1b[3;1H\u0301");
    EXPECT_EQ(s.cursorCol(), 0);
}

// As the system's own table has it, or a program's cursor is somewhere else than the text.
TEST(Vt, CharactersAreAsWideAsProgramsThink) {
    using fbx::term::charWidth;
    for (const char32_t c : {U'가', U'が', U'漢', U'😀', U'🏽', U'🛜', U'☰', U'㉐'}) EXPECT_EQ(charWidth(c), 2) << static_cast<uint32_t>(c);
    for (const char32_t c : {U'\u3099', U'\u309a', U'\u302a', U'\u0670', U'\u200d', U'\ufe0f'}) EXPECT_EQ(charWidth(c), 0) << static_cast<uint32_t>(c);
    for (const char32_t c : {U'é', U'│', U'①', U'㉈', U'♥'}) EXPECT_EQ(charWidth(c), 1) << static_cast<uint32_t>(c);
}

TEST(Vt, PartsAfterAColonBelongToTheOneBefore) {
    using namespace fbx::term;
    Screen s(12, 1);
    s.feed("\x1b[4:3mA\x1b[1;4:0mB\x1b[0;38:2::10:20:30mC\x1b[38:2:1:2:3;1mD\x1b[0;58:2::9:9:9;48:5:7mE\x1b[0;58:5:3;3mF");
    const auto& l = s.line(0);
    EXPECT_EQ(l[0].style.attrs, kUnderline);
    EXPECT_EQ(l[1].style.attrs, kBold);
    EXPECT_EQ(l[2].style.fg, Color::rgb(10, 20, 30));
    EXPECT_EQ(l[3].style.fg, Color::rgb(1, 2, 3));
    EXPECT_EQ(l[3].style.attrs, kBold);
    EXPECT_EQ(l[4].style.bg, Color::indexed(7));
    EXPECT_EQ(l[4].style.attrs, 0);
    EXPECT_EQ(l[5].style.attrs, kItalic);
    s.feed("\x1b[4:mG\x1b[38:9:1mH\x1b[38:2m\x1b[:::m\x1b[4:");
}

TEST(Vt, AScrollRegionLongerThanTheScreenEndsWithIt) {
    Screen s(4, 4);
    s.feed("a\r\nb\r\nc\r\nd\x1b[2;999r\x1b[4;1H\n");
    EXPECT_EQ(s.text(), "a\nc\nd\n");
}

TEST(Vt, LinesKeepTheirPlaceWhenTheScrollbackIsCleared) {
    Screen s(4, 2);
    s.feed("a\r\nb\r\nc\r\nd");
    EXPECT_EQ(s.textBetween(3, 0, 3, 3), "d");
    s.feed("\x1b[3J");
    EXPECT_EQ(s.textBetween(3, 0, 3, 3), "d");
    EXPECT_EQ(s.absoluteLine(1), nullptr);
}

TEST(Vt, TheMainScreenIsWholeAfterAWidthChangeBehindTheOther) {
    Screen s(6, 3);
    s.feed("a\r\nb\r\nc\r\nd\r\ne\x1b[?1047hxx");
    s.resize(4, 3);
    s.feed("\x1b[?1047l");
    EXPECT_EQ(s.text(), "c\nd\ne\n");
}

TEST(Vt, AnUnfinishedStringDoesntTakeWhatComesAfter) {
    Screen s(20, 2);
    s.feed("\x1bPnever finished\x1b[1mok");              // a program stopped in the middle of one
    EXPECT_EQ(s.text(), "ok\n");
    EXPECT_TRUE(s.line(0)[0].style.attrs & fbx::term::kBold);
    s.feed("\r\x1b[2K\x1b_x\x1b\\a\x1b^y\x18" "b\x1b]0;z\x1a" "c");
    EXPECT_EQ(s.text(), "abc\n");
    EXPECT_EQ(s.title(), "");
}

TEST(Vt, AskingForKeyOptionsIsNoUnderline) {
    Screen s(10, 2);
    s.feed("\x1b[?4m\x1b[>4;2ma");                       // vim's
    EXPECT_EQ(s.line(0)[0].style.attrs, 0);
}

TEST(Vt, HalvesOfWideCharactersGoWhenALineMoves) {
    Screen s(6, 2);
    s.feed("가나다\r\x1b[@");                             // 다 is cut at the edge
    EXPECT_EQ(s.text(), " 가나\n");
    EXPECT_EQ(s.line(0)[5].width, 1);
    s.feed("\r\x1b[2K가나다\r\x1b[P");                    // 가's first half goes
    EXPECT_EQ(s.text(), " 나다\n");
    s.feed("\r\x1b[2K가나다\r\x1b[4ha\x1b[4l");
    EXPECT_EQ(s.text(), "a가나\n");
    EXPECT_EQ(s.line(0)[5].width, 1);
    Screen one(1, 2);
    one.feed("가a");
    EXPECT_EQ(one.text(), "a\n");
}

TEST(Vt, WhatIsNoUtf8IsNoText) {
    Screen s(20, 1);
    s.feed("\xf7\xbf\xbf\xbf|\xed\xa0\x80|\xe0\x81\x81|\xc1\x81|한😀");
    EXPECT_EQ(s.text(), "\uFFFD|\uFFFD|\uFFFD|\uFFFD|한😀\n");
}

// A program's full screen made narrower: a wide character at the new edge isn't left half.
TEST(Vt, NoHalfOfAWideCharacterAtANewEdge) {
    Screen s(6, 2);
    s.feed("\x1b[?1049ha\uc548b");
    s.resize(2, 2);
    EXPECT_EQ(s.text(), "a\n");
    EXPECT_EQ(s.line(0)[1].width, 1);
}

// Erasing the end of a line where the next wide character didn't fit leaves the one there whole.
TEST(Vt, ErasingAWrapsSpaceLeavesTheCharacterBeforeIt) {
    Screen s(3, 3);
    s.feed("\uc548\uc548\x1b[1;3H\x1b[K");
    EXPECT_EQ(s.lineText(0), "\uc548");
    EXPECT_EQ(s.line(0)[0].width, 2);
    EXPECT_EQ(s.line(0)[1].width, 0);
}

// A few bytes that ask for very much, over and over, don't stop the window.
TEST(Vt, AskingForVeryMuchTakesNoTime) {
    Screen s(80, 24);
    std::string many = "a";
    for (int i = 0; i < 100000; ++i) many += "\x1b[65535b\x1b[65535I";
    const auto from = std::chrono::steady_clock::now();
    s.feed(many);
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds(8));
    s.feed("\x1b[2J\x1b[H-\x1b[9b");                    // (what it's for)
    EXPECT_EQ(s.lineText(0), "----------");
}

// Links are numbered again after very many: an old one doesn't become a new address.
TEST(Vt, AnOldLinkIsNeverAnotherAddress) {
    Screen s(80, 3);
    s.feed("\x1b]8;;http://first/\x07x\x1b[2;1H");
    ASSERT_EQ(s.link(s.line(0)[0].link), "http://first/");
    for (int i = 0; i < 65535; ++i) s.feed("\x1b]8;;http://n/" + std::to_string(i) + "\x07y\r");
    EXPECT_EQ(s.link(s.line(0)[0].link), "");
    EXPECT_EQ(s.link(s.line(1)[0].link), "http://n/65534");
}

// After a full reset the lines have new numbers: what was selected is gone, not other text.
TEST(Vt, AFullResetUsesNoLineNumberAgain) {
    Screen s(5, 2);
    s.feed("one\r\ntwo\r\nsix");
    ASSERT_EQ(s.textBetween(0, 0, 0, 4), "one");
    s.feed("\x1b" "cnew");
    EXPECT_EQ(s.absoluteLine(0), nullptr);
    EXPECT_EQ(s.textBetween(s.dropped(), 0, s.dropped(), 4), "new");
}

TEST(Vt, SurvivesGarbage) {
    Screen s(13, 7);
    uint32_t x = 12345;
    std::string junk;
    for (int i = 0; i < 200000; ++i) {
        x = x * 1103515245 + 12345;
        const char pick[] = "\x1b[;?0123456789HJKLMPm@ABCDrhl\r\n\t\x08 a한";
        junk += pick[(x >> 16) % (sizeof pick - 1)];
    }
    s.feed(junk);
    s.resize(5, 3);
    s.feed(junk);
    EXPECT_GE(s.cursorRow(), 0);
    EXPECT_LT(s.cursorRow(), s.rows());
    EXPECT_LT(s.cursorCol(), s.cols());
}

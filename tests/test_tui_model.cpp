// tests/test_tui_model.cpp — pure-model tests for the TUI state layer.
// No FTXUI, no terminal: everything here runs headless against the same
// engine entry point (evalLine) the REPL uses.
// Build: clang++ -std=c++17 -Isrc tests/test_tui_model.cpp
//        src/tui/model.cpp src/calc.cpp src/lineedit.cpp -o test_tui_model
#include "tui/model.h"

#include <cmath>
#include <iostream>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const std::string& what) {
    if (ok) {
        g_pass++;
    } else {
        g_fail++;
        std::cerr << "FAIL: " << what << "\n";
    }
}

template <typename A, typename B>
static void checkEq(const A& got, const B& want, const std::string& what) {
    if (got == want) {
        g_pass++;
    } else {
        g_fail++;
        std::cerr << "FAIL: " << what << ": got '" << got << "' want '" << want << "'\n";
    }
}

static bool contains(const std::string& s, const std::string& needle) {
    return s.find(needle) != std::string::npos;
}

int main() {
    using tui::Model;

    // --- buffer editing ---
    {
        Model m;
        m.insertChar('2');
        m.insertChar('+');
        m.insertChar('3');
        checkEq(m.buffer(), std::string("2+3"), "insertChar builds buffer");
        m.backspace();
        checkEq(m.buffer(), std::string("2+"), "backspace removes last char");
        m.setText("9*9");
        checkEq(m.buffer(), std::string("9*9"), "setText replaces buffer");
        m.clearBuffer();
        checkEq(m.buffer(), std::string(""), "clearBuffer empties buffer");
        m.backspace(); // no-op on empty, must not crash
        checkEq(m.buffer(), std::string(""), "backspace on empty is safe");
    }

    // --- successful eval mirrors the REPL result line ---
    {
        Model m;
        m.setText("2+3");
        m.submit();
        checkEq(m.entries().size(), (size_t)1, "submit appends one entry");
        checkEq(m.entries()[0].input, std::string("2+3"), "entry echoes input");
        checkEq(m.entries()[0].output, std::string("= 5"), "result line is '= 5'");
        check(!m.entries()[0].isError, "successful eval is not an error");
        checkEq(m.buffer(), std::string(""), "submit clears the buffer");
        checkEq(m.history().size(), (size_t)1, "submit pushes history");
        checkEq(m.history()[0], std::string("2+3"), "history holds the line");
    }

    // --- caret-style diagnostics on errors (mirrors main.cpp) ---
    {
        Model m;
        m.setText("2 3");
        m.submit();
        check(m.entries()[0].isError, "'2 3' is an error entry");
        check(contains(m.entries()[0].output, "^"), "error output has a caret line");
        check(contains(m.entries()[0].output,
                       "implicit multiplication between two numbers"),
              "error output has the engine message");
        // The engine reports col 3 (the second token); the caret must land
        // under it exactly like the REPL's printCaretError does.
        size_t nl = m.entries()[0].output.find('\n');
        checkEq(m.entries()[0].output.substr(0, nl), std::string("  ^"),
                "caret column aligns under the offending token (col 3)");
    }

    // --- unknown identifiers error through the engine ---
    {
        Model m;
        m.setText("bogusword");
        m.submit();
        check(m.entries()[0].isError, "unknown word is an error");
        check(contains(m.entries()[0].output, "unknown name: bogusword"),
              "unknown name message");
    }

    // --- empty / separator-only input stays a silent no-op ---
    {
        Model m;
        m.submit(); // empty buffer
        checkEq(m.entries().size(), (size_t)0, "empty submit adds no entry");
        checkEq(m.history().size(), (size_t)0, "empty submit adds no history");
        m.setText(";");
        m.submit();
        checkEq(m.entries().size(), (size_t)0, "';' adds no entry");
        checkEq(m.history().size(), (size_t)1, "';' still joins history (REPL law)");
        m.setText("   ");
        m.submit();
        checkEq(m.entries().size(), (size_t)0, "whitespace adds no entry");
        checkEq(m.history().size(), (size_t)2, "whitespace joins history");
    }

    // --- variable assignment bridges into the engine Context ---
    {
        Model m;
        m.setText("x = 2+3");
        m.submit();
        checkEq(m.entries()[0].output, std::string("= 5"), "assignment prints value");
        checkEq(m.context().vars.at("x"), 5.0, "x lands in ctx.vars");
        checkEq(m.context().vars.at("ans"), 5.0, "ans follows the assignment");
        m.setText("ans * 2"); // no-arg command word with arg -> expression
        m.submit();
        checkEq(m.entries()[1].output, std::string("= 10"), "'ans * 2' evaluates");
        check(!m.entries()[1].isError, "'ans * 2' is not swallowed as a command");
    }

    // --- user functions ---
    {
        Model m;
        m.setText("sq(x) = x^2");
        m.submit();
        checkEq(m.context().funcs.size(), (size_t)1, "user function defined");
        m.setText("sq(3)");
        m.submit();
        checkEq(m.entries()[1].output, std::string("= 9"), "user function callable");
    }

    // --- engine semantics ride along (postfix %, right-assoc ^) ---
    {
        Model m;
        m.setText("50%");
        m.submit();
        checkEq(m.entries()[0].output, std::string("= 0.5"), "postfix percent");
        m.setText("2^3^2");
        m.submit();
        checkEq(m.entries()[1].output, std::string("= 512"), "^ right-assoc");
        m.setText("mod(10,3)");
        m.submit();
        checkEq(m.entries()[2].output, std::string("= 1"), "mod(x,y)");
    }

    // --- multi-statement lines return the last result ---
    {
        Model m;
        m.setText("1+1; 2*3");
        m.submit();
        checkEq(m.entries()[0].output, std::string("= 6"), "last statement wins");
    }

    // --- history recall order: newest first, then back to a fresh line ---
    {
        Model m;
        for (const char* e : {"1+1", "2+2", "3+3"}) {
            m.setText(e);
            m.submit();
        }
        m.historyUp();
        checkEq(m.buffer(), std::string("3+3"), "first Up recalls newest");
        m.historyUp();
        checkEq(m.buffer(), std::string("2+2"), "second Up goes older");
        m.historyUp();
        checkEq(m.buffer(), std::string("1+1"), "third Up reaches oldest");
        m.historyUp();
        checkEq(m.buffer(), std::string("1+1"), "Up at oldest stays put");
        m.historyDown();
        checkEq(m.buffer(), std::string("2+2"), "Down walks back");
        m.historyDown();
        checkEq(m.buffer(), std::string("3+3"), "Down reaches newest");
        m.historyDown();
        checkEq(m.buffer(), std::string(""), "Down past newest returns to fresh line");
        // Draft is restored: type something, recall, come back.
        m.insertChar('9');
        m.historyUp();
        checkEq(m.buffer(), std::string("3+3"), "Up after typing recalls newest");
        m.historyDown();
        checkEq(m.buffer(), std::string("9"), "Down restores the typed draft");
    }

    // --- history survives eval errors too (every non-empty line joins) ---
    {
        Model m;
        m.setText("2 3");
        m.submit();
        checkEq(m.history().size(), (size_t)1, "errored line joins history");
    }

    // --- quit flag ---
    {
        Model m;
        check(!m.quitRequested(), "fresh model does not want to quit");
        m.requestQuit();
        check(m.quitRequested(), "requestQuit sets the flag");
    }

    // --- escape chord: Esc arms, q quits, anything else cancels ---
    {
        Model m;
        m.pressEscape();
        check(m.escPending(), "Escape arms the chord");
        m.pressEscape();
        check(!m.escPending(), "second Escape disarms");
        m.pressEscape();
        check(m.charAfterEscape('q'), "q after Escape completes the chord");
        check(m.quitRequested(), "chord quit sets the flag");
        check(!m.escPending(), "chord consumed the arm");
        m.pressEscape();
        check(!m.charAfterEscape('x'), "other char does not quit");
        check(!m.escPending(), "other char cancels the chord");
        m.pressEscape();
        m.cancelEscape();
        check(!m.escPending(), "cancelEscape disarms");
    }

    // --- commands: vars / funcs / builtins / help ---
    {
        Model m;
        m.setText("x = 1");
        m.submit();
        m.setText("vars");
        m.submit();
        check(contains(m.entries()[1].output, "x = 1"), "vars lists user variable");
        check(contains(m.entries()[1].output, "pi = "), "vars lists builtins");
        m.setText("funcs");
        m.submit();
        checkEq(m.entries()[2].output, std::string("(no user functions)"),
                "funcs empty message");
        m.setText("sq(x) = x^2");
        m.submit();
        m.setText("funcs");
        m.submit();
        checkEq(m.entries()[4].output, std::string("sq(x)"), "funcs lists signature");
        m.setText("builtins");
        m.submit();
        check(contains(m.entries()[5].output, "built-in functions"), "builtins header");
        check(contains(m.entries()[5].output, "sqrt/"), "builtins lists sqrt");
        m.setText("help");
        m.submit();
        check(contains(m.entries()[6].output, "Ctrl+Q"), "help documents Ctrl+Q");
        check(contains(m.entries()[6].output, "Esc then q"), "help documents Esc q");
    }

    // --- commands: del ---
    {
        Model m;
        m.setText("x = 5");
        m.submit();
        m.setText("del x");
        m.submit();
        checkEq(m.entries()[1].output, std::string("deleted variable: x"),
                "del removes variable");
        checkEq(m.context().vars.count("x"), (size_t)0, "x gone from context");
        m.setText("del pi");
        m.submit();
        checkEq(m.entries()[2].output, std::string("cannot delete built-in: pi"),
                "builtins are protected");
        m.setText("del nosuch");
        m.submit();
        check(m.entries()[3].isError, "missing name is an error");
        checkEq(m.entries()[3].output,
                std::string("no such variable or function: nosuch"), "missing name msg");
        m.setText("del");
        m.submit();
        checkEq(m.entries()[4].output, std::string("usage: del <name>"), "del usage");
    }

    // --- commands: reset keeps builtins, drops user state ---
    {
        Model m;
        m.setText("x = 5");
        m.submit();
        m.setText("f(y) = y+1");
        m.submit();
        m.setText("reset");
        m.submit();
        checkEq(m.entries()[2].output, std::string("state reset"), "reset message");
        checkEq(m.context().vars.count("x"), (size_t)0, "reset drops user vars");
        checkEq(m.context().funcs.size(), (size_t)0, "reset drops funcs");
        check(m.context().vars.count("pi") == 1, "reset keeps builtins");
        checkEq(m.context().vars.at("ans"), 0.0, "reset zeroes ans");
    }

    // --- commands: angle units feed the engine ---
    {
        Model m;
        checkEq(m.angleName(), std::string("rad"), "default angle is rad");
        m.setText("deg");
        m.submit();
        checkEq(m.entries()[0].output,
                std::string("angle unit: deg (trig + inverse trig follow it)"),
                "deg message");
        checkEq(m.angleName(), std::string("deg"), "angleName follows context");
        m.setText("sin(30)");
        m.submit();
        checkEq(m.entries()[1].output, std::string("= 0.5"), "deg makes sin(30)=0.5");
        m.setText("grad");
        m.submit();
        checkEq(m.angleName(), std::string("grad"), "grad sets grad");
        m.setText("rad");
        m.submit();
        checkEq(m.angleName(), std::string("rad"), "rad sets rad");
    }

    // --- no-arg command with trailing text evaluates as expression ---
    {
        Model m;
        m.setText("vars extra");
        m.submit();
        check(m.entries()[0].isError, "'vars extra' is an expression, not the command");
    }

    // --- quit / exit / q commands leave the TUI ---
    {
        Model m;
        m.setText("quit");
        m.submit();
        check(m.quitRequested(), "'quit' command requests quit");
        Model m2;
        m2.setText("exit");
        m2.submit();
        check(m2.quitRequested(), "'exit' command requests quit");
        Model m3;
        m3.setText("q");
        m3.submit();
        check(m3.quitRequested(), "'q' command requests quit");
    }

    // --- transcript scroll + clear ---
    {
        Model m;
        for (int i = 0; i < 10; i++) {
            m.setText(std::to_string(i) + "+1");
            m.submit();
        }
        checkEq(m.scroll(), (size_t)10, "appends pin scroll to the bottom");
        check(m.followBottom(), "fresh transcript follows the bottom");
        m.scrollUp(3);
        checkEq(m.scroll(), (size_t)7, "scrollUp moves by the amount");
        check(!m.followBottom(), "scrolling unpins");
        m.scrollUp(100);
        checkEq(m.scroll(), (size_t)0, "scrollUp clamps at zero");
        m.scrollDown(100);
        checkEq(m.scroll(), (size_t)10, "scrollDown re-pins at the bottom");
        check(m.followBottom(), "scrollDown past the end follows again");
        m.clearTranscript();
        checkEq(m.entries().size(), (size_t)0, "clear empties the transcript");
        checkEq(m.scroll(), (size_t)0, "clear resets scroll");
        check(m.followBottom(), "clear re-pins");
        m.scrollUp(3); // safe on an empty transcript
        checkEq(m.scroll(), (size_t)0, "scrollUp on empty stays at zero");
    }

    // --- clear command clears the transcript ---
    {
        Model m;
        m.setText("1+1");
        m.submit();
        m.setText("clear");
        m.submit();
        checkEq(m.entries().size(), (size_t)0, "'clear' command empties transcript");
        checkEq(m.history().size(), (size_t)2, "'clear' still joins history");
    }

    std::cout << "tui model tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
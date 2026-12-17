#include "tui/model.h"
#include "tui/ui.h"

#include <ftxui/component/app.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include <unistd.h>

#include <iostream>
#include <string>

namespace {

// Headless render gate: build the UI tree, render it into a fixed 100x30
// screen (no pty, no terminal-size detection — Dimension::Full() yields 0x0
// on shells without a real terminal), print it, exit. With an expression
// argument the model evaluates it first, so the render shows the result.
int renderSmoke(const std::string* expr) {
    tui::Model model;
    if (expr) {
        model.setText(*expr);
        model.submit();
    }
    tui::Ui ui(model);
    ftxui::Element tree = ui.render();
    ftxui::Screen screen = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(30));
    ftxui::Render(screen, tree);
    std::cout << screen.ToString();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    bool smoke = false;
    std::string smokeExpr;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--render-smoke") {
            smoke = true;
            if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
                smokeExpr = argv[++i];
            }
        } else if (a == "--help" || a == "-h") {
            std::cout << "Plusalator TUI - fullscreen calculator edition\n"
                      << "Usage: plusalator-tui [--render-smoke [expr]]\n"
                      << "Keys: Enter eval · Up/Down history · Ctrl+U/D scroll ·\n"
                      << "      Ctrl+Q or Esc then q quit\n";
            return 0;
        } else {
            std::cerr << "unknown argument: " << a << "\n";
            return 1;
        }
    }

    if (smoke) return renderSmoke(smoke ? &smokeExpr : nullptr);

    // A fullscreen loop without a real terminal just misbehaves (FTXUI #67:
    // no size detection either), so fail loudly instead.
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        std::cerr << "plusalator-tui needs a real terminal "
                  << "(headless renders: --render-smoke [expr])\n";
        return 1;
    }

    tui::Model model;
    tui::Ui ui(model);
    ftxui::App app = ftxui::App::Fullscreen();
    app.Loop(ui.buildRoot(app.ExitLoopClosure()));
    return 0;
}
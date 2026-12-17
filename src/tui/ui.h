#pragma once

#include <functional>
#include <string>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "model.h"

namespace tui {

// Wires the persistent FTXUI components to the Model. Elements are rebuilt
// every frame; the Input component is created once and bound to the model's
// buffer, so typing, history recall and programmatic edits share one string.
class Ui {
public:
    explicit Ui(Model& model);

    // Component tree for App::Loop: a root CatchEvent over a Renderer of a
    // single-child container. `exitLoop` terminates the app on quit (may be
    // empty for headless use, where nothing can leave a loop).
    ftxui::Component buildRoot(const std::function<void()>& exitLoop);

    // Per-frame element tree: header, transcript, input row, help hint and
    // the variables pane.
    ftxui::Element render();

private:
    bool handleEvent(const ftxui::Event& event, const std::function<void()>& exitLoop);
    void quit(const std::function<void()>& exitLoop);

    Model& model_;
    ftxui::Component input_; // persistent, bound to model_.buffer()
};

} // namespace tui
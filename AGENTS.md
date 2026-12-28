# Plusalator — Agent Instructions

> **Discontinued / archived.** No new work. Use Pythonator instead.
Fancy interactive C++17 calculator REPL, standard library only, single binary.
Engine semantics modeled on Qalculate (qcalc/qalc). Parses/evaluates in src/calc.h/calc.cpp,
raw-mode line editor in src/lineedit.{h,cpp}, REPL/theme/prompt in src/main.cpp,
embedded figlet banner in src/banner.h.

# Commands
- Build/run/gate: `make` (build plusalator), `make run` (run with TMPDIR), `make check`
  (`tests/test.sh` 311 engine/fuzz+REPL assertions + `clang++ -fsyntax-only src/calc.cpp src/main.cpp`
  + TUI model tests + headless render smoke), `make tui` (build build-tui/plusalator-tui),
  `make clean`, `make install` (honors $PREFIX; Termux $PREFIX auto-set), `make banner`
  (regenerate src/banner.h via figlet).
- Single expression headlessly: `./plusalator --eval "<expr>"` (bare output, exit 0 even on
  error; no prompt/banner/color unless FORCE_COLOR=1).
- Commit-per-milestone: every behavior change lands with its test and `make check` green
  before committing.

# TUI edition (FTXUI)
- Separate binary `build-tui/plusalator-tui` via `make tui`. The stdlib REPL stays untouched:
  same engine (src/calc.cpp linked into both), zero changes to src/calc.*, src/lineedit.*,
  src/main.cpp, or the default `make` build/flags.
- tui/CMakeLists.txt FetchContents FTXUI **v7.0.3** (pinned; network needed on the first
  configure only, cached in build-tui/_deps afterwards). v7 renamed ScreenInteractive -> `App`
  (Pixel -> Cell, Image -> Surface); v6-era tutorial code will NOT compile against this pin.
  FTXUI needs cmake >= 3.12 (fine under 4.x). Keep builds at -j2 on Termux.
- Sources: src/tui/model.{h,cpp} (FTXUI-free pure state — input buffer, in-memory history,
  transcript, scroll, quit/escape-chord flags, engine Context bridge; evaluates through
  `evalLine`, the exact entry point the REPL uses), src/tui/ui.{h,cpp} (persistent Input
  component + per-frame element tree), src/tui/main.cpp (App::Fullscreen loop + --render-smoke).
- Headless render gate: `plusalator-tui --render-smoke [expr]` renders the UI tree into
  `Screen::Create(Dimension::Fixed(100), Dimension::Fixed(30))` and prints `ToString()` —
  deterministic, no pty. Never rely on `Dimension::Full()` headless (0x0 without a real
  terminal). tests/test_render_smoke.sh asserts on the rendered text; both new TUI tests run
  inside `make check`. `make clean` removes build-tui.
- Model tests: tests/test_tui_model.cpp — compiled by `make check` with
  `clang++ -std=c++17 -Isrc` (model.cpp + calc.cpp + lineedit.cpp, no FTXUI).
- TUI scope: expression eval + variables/functions/ans + `help` `vars` `funcs` `builtins`
  `del` `reset` `clear` `deg` `rad` `grad` `quit`/`exit`/`q`. REPL-only commands (plot, table,
  stats, units, bench, memory ms/mr/m+/m-/mc, mode, theme/settings, export, constants, primes,
  factorize) are documented out of scope in the TUI help + README.
- Quit keys: Ctrl+Q, or Esc then q; Ctrl+C exits via FTXUI's built-in signal handler.
  FTXUI Input binds the model's buffer by reference — one string for typing/recall/programmatic
  edits; root CatchEvent handles Return/arrows BEFORE the Input sees them.
- The core REPL remains stdlib-only: no dependency may leak into src/main.cpp, src/calc.*,
  or the default `make` build.

# Engine laws
- `%` = postfix percent (50% = 0.5); modulo = mod(x,y) — NEVER C-style remainder.
- `^` right-assoc, binds tighter than unary (-2^2=-4, 2^3^2=512).
- Implicit multiplication inserted by parser (2x, 2(3+4), (2+3)(4+5), 2sin(pi/2),
  x(3), -2x = -(2x)); number-number ban ("2 3" = syntax error with caret).
- User functions: the body AST is cloned once at definition (`b->right()->clone()`
  in `evalStmt`, `src/calc.cpp:452`) and shared by every call; callDepth cap 64,
  graceful "recursion too deep", never a stack crash.
- Name resolution order in `Call::eval`: builtins → variadic specialFuns
  (min/max/mean/gcd/lcm/log) → user functions → variable implicit multiplication.
  A defined function must never be shadowed by a same-named variable.
- `ncr`/`npr` accumulate in exact 128-bit integer arithmetic while the result
  fits; only on 128-bit overflow do they fall back to the double loop.
- NEVER crash/hang — fuzz-gate (`tests/test.sh` fuzz loop) before any milestone claim.
- `--eval` output = machine-readable bare lines only (number or caret+error).

# REPL laws
- Ctrl+C NEVER exits (clears buffer); Ctrl+D exits only on empty buffer.
- Ghost autosuggest: dim history suffix after cursor; accept with Right or Ctrl+F.
- Bracketed paste inserts literally, never auto-executes.
- Transient prompt: full ornament ⟨ plusa ⟩ ➤ on active line only; executed lines redraw
  dim `⟨ ·· ⟩ ➤ <input>`; Ctrl+C clear shows dim transient prompt with short dim rule above.
- Commands: `help` `vars` `funcs` `builtins` (every built-in fn + arity) `history` `clear`
  `theme` (list) `settings` (switch theme)
  `ans` (last answer) `constants` (built-ins) `reset` (clear user vars/funcs) `del <name>`
  (remove var/func) `config` (config path + active theme) `version` / `about`
  `quit`/`exit`/`q`.
- Multi-line continuation: a line with unbalanced `(` stays open at a dim `... ` prompt
  until parens balance (lines join with single spaces, so error carets stay aligned);
  an empty continuation line cancels the whole entry.
- v1.2.0 commands: `ms <expr>` / `mr` / `m+` / `m-` / `mc` (memory slots — `mr` feeds
  `ans`), `deg` / `rad` / `grad` (angle unit for trig + inverse trig), `mode
  <dec|hex|oct|bin|sci>` (output radix; hex/oct/bin only for integral values). All three
  persist via `saveSettings()` (theme+angle+mode in one KEY=VALUE config) and are
  restored on launch.
- No-argument commands (ans, vars, theme, ...) with trailing text evaluate as
  expressions — `ans * 2` must not be swallowed by the `ans` command.

# Visual laws
- NO hand-drawn ASCII art — banner is embedded figlet output (src/banner.h), runtime
  only colors it top→bottom gradient; regenerate only via `make banner`.
- NO_COLOR / TERM=dumb strip all formatting (isatty required for color).
- Prompt ornament glyphs are standard BMP (U+27E8/27E9 ⟨⟩, U+27A9 ➤, U+00B7 ·),
  never nerd-font PUA codepoints.
- Right-side dim status on line 1: theme · N vars · M funcs (+ `· deg|hex|M`
  when non-default); 20 themes: greenit (default), mono, ocean, ember, sakura,
  midnight, nord, catppuccin, tokyonight, dracula, gruvbox, solarized, cyberpunk,
  matrix, sunset, aurora, neon, retro, bluney, yellen; `settings` switches theme and persists
  theme + angle unit + output radix to `$HOME/.config/plusalator/config`. ESC alone
  is ignored by the editor (Ctrl+C clears the buffer, Ctrl+D exits).

# Examples
- ✅ Correct: changing a builtin's behavior → edit src/calc.cpp → add/update assertion in
  tests/test.sh → `make check` → commit.
- ❌ Wrong: hand-editing banner.h letters (regenerate via figlet), skipping `make check`,
  hand-drawing ASCII art.

# Completion report (required end of every task)
Files changed + diff hunks · `make check` transcript · what could not be verified and why

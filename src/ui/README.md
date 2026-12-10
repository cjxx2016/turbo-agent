# turbo-agent TUI layering

The interactive console is an optional display layer. The shell never runs the
agent loop: `app::FlowTaskExecutor` submits a prompt to `SingleAgentFlow`, and
`TranscriptProjection` turns `core::Event` values into a `ViewModel` that
`AgentUi` renders. The legacy `AgentObserver` bridge remains for plain mode and
for the approval/input shell; the agent core never calls the terminal, and
removing the TUI (`--plain`) changes no agent behaviour.

```
src/core/approval.h     shell-facing approval contract (no policy.h)
src/presentation/view_model.h  shell-independent read model
src/app/task_executor.* FlowTaskExecutor (pimpl; hides Agent/runtime)
src/observer.h          legacy event interface (task/chat/stream/tool/notice/todos)
src/plain_observer.*    default line-oriented output (historical behaviour)
src/ui/agent_ui.*       ViewModel renderer + input thread, render thread,
                        health monitor, REPL read_line(), approval modal
src/ui/screen.*         layout and in-place rendering of the live tail
src/ui/terminal.*       Win32 console: VT, raw input, UTF-8->UTF-16 writes
src/ui/line_editor.*    pure editing model: caret, history, kill/yank basics
src/ui/keys.*           INPUT_RECORD -> KeyEvent translation
src/ui/text.*           UTF-8 and terminal-cell width/wrap/sanitise helpers
src/ui/theme.*          Style -> ANSI palette; one switch disables colour
src/ui/health.*         short-timeout WinHTTP probe of llama-server /health
src/ui/log_tail.*       bounded tail reader for server.log
src/repl.*              slash-command registry shared by both front ends
```

## Threading

- The main thread runs the agent and only *posts* events (all observer methods
  are non-blocking and thread-safe).
- The render thread owns `Screen`, `LineEditor`, menu state and all console
  output. It consumes the event queue and redraws the live tail.
- The input thread only translates console records and posts `KeyEvent`s.
- The health thread probes `/health` every 2 s and publishes an atomic state.
- `read_line()` blocks on a submitted-line queue; the render thread echoes the
  line immediately, so input submitted while a task is running is queued.

Consequence: there is a single writer to the terminal, so no locking is needed
around rendering and the in-place tail bookkeeping stays correct.

## Rendering invariants

- Committed transcript lines are append-only scrollback.
- Everything dynamic (streaming partial line, thinking preview, status, slash
  menu, input box) is the "tail". After a frame the cursor sits on the empty
  line below the tail; the next frame moves up `tail_height` lines, clears, and
  redraws. `ENABLE_WRAP_AT_EOL_OUTPUT` is disabled and every line is wrapped to
  `cols - 2` cells, so the cursor never desynchronises. The reserved right
  columns hold an app-drawn scrollbar, redrawn with absolute cursor moves that
  are bracketed by save/restore so the relative tail bookkeeping is unaffected.
  SGR mouse press/drag/release reports update the same `view_offset_` as the
  wheel; Win32 `MOUSE_EVENT` records are the fallback.
- The tail is capped to `rows - 1`; low-value pieces (thinking body, menu,
  partial history) are trimmed first.
- All model/tool text passes through `sanitize_utf8` (control characters and
  bidi overrides are dropped) before it reaches the terminal.

## Extending

Add a new progress signal:

1. add a `core::EventKind` (or a payload field) in `src/core/contract.h`;
2. emit it from the endpoint/runtime adapter, or map the existing observer
   callback in `src/runtime/legacy_observer_adapter.cpp`;
3. project it into `ViewModel` in
   `src/presentation/transcript_projection.cpp`;
4. render it in `AgentUi::render_view_model()` / `screen.cpp`.

Plain mode can keep using `src/plain_observer.cpp`; add the corresponding
observer callback there (and to the bridge) only when line output needs it.
The approval modal uses `core::ApprovalRequest/Decision`; policy details stay
behind `LocalAgentEndpoint`.

Add a slash command:

1. append a `ReplCommandInfo` entry in `repl.cpp` (the menu and Tab completion
   pick it up automatically);
2. handle the name in `repl_execute()`;
3. if it needs session/UI data, extend `ReplServices` rather than reaching into
   global state.

Change appearance: `src/ui/theme.cpp` owns every ANSI sequence. Layout lives in
`screen.cpp` (`build_*` helpers). No other file writes escape codes.

## Tests

`xmake build ui-tests && build\windows\x64\release\ui-tests.exe`

Covers UTF-8 round-trips, CJK/emoji cell widths, word wrapping, sanitisation,
caret/editing/history behaviour and log tail reading. The console loop itself is
exercised through a ConPTY harness during development; `--plain` remains the
testable/pipe-friendly path.

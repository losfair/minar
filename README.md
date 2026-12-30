# minar

A minimal agent runtime in one C file. It drives `claude`, `codex`, any ACP
agent (`acp`, with built-in presets `agy` and `vibe`), or OpenAI-compatible
endpoints (`openai`) as one resident process/context per context window, logs
everything to a JSONL transcript, and when a window fills up it simply starts a
fresh window whose first message points at that transcript.

## Install

Prebuilt binaries (static musl on Linux `x86_64`/`aarch64`, native on macOS `aarch64`):

    curl -fsSL https://raw.githubusercontent.com/losfair/minar/main/install.sh | bash

Set `MINAR_INSTALL_DIR` (default `~/.local/bin`, or `/usr/local/bin` as root) or `MINAR_VERSION` (default latest) to override.

## Build

Needs a C11 compiler, jansson, and libedit (`apt install libjansson-dev libedit-dev`; macOS ships libedit; OpenBSD ships libedit/readline headers: `pkg_add jansson gmake` then `gmake`).

    make                # embeds comment-stripped, compacted minar.c for `minar --source`
    make test           # mock tests, plain and ASan/UBSan builds

You can also compile `minar.c` directly without `make`:

    cc -std=c11 -O2 -o minar minar.c -ljansson -ledit

The agent CLIs are found on `PATH`. Your environment is passed through untouched
(subscription logins, API keys, OpenRouter, `CLAUDE_CONFIG_DIR`, `CODEX_HOME`...);
minar only adds `DISABLE_AUTO_COMPACT=1`, `AGY_CLI_AUTO_COMPACT_OVERRIDE=1000000`
and, as root, `IS_SANDBOX=1` when they are not already set.

## Use

    minar [--driver claude|codex|acp|agy|vibe|openai] [--model M] [--handoff-at 0.75|TOKENS] [--resume [ID]] [--rpc]
    minar call <tool>                  # payload on stdin (e.g. heredoc <<'EOF')
    minar --source | --version

- `--driver acp` (presets `--driver agy`, `--driver vibe`): generic Agent Client Protocol (ACP JSON-RPC 2.0) backend. For `--driver acp`, set `MINAR_ACP_CMD` to the shell command executed via `/bin/sh -c` (prefix `exec ` for single commands, e.g. `MINAR_ACP_CMD="exec gemini --experimental-acp"`, so the agent is direct child of minar for clean signal escalation). `--driver agy` (`exec agy acp --dangerously-skip-permissions --disable-telemetry`) and `--driver vibe` (`exec vibe-acp`) are built-in presets on the same ACP driver. Model selection negotiates `session/set_config_option` (`category`/`id == "model"`) when advertised by `session/new` and falls back to `session/set_model`; `session/request_permission` auto-approves preferring `allow_always` (then `allow_once`); if an ACP agent rejects concurrent mid-turn `session/prompt` (e.g. `vibe-acp`), minar queues the steer and delivers it automatically as soon as the active prompt completes.

- `--rpc`: NDJSON JSON-RPC 2.0 over `stdin`/`stdout`, delimited strictly by `\n` bytes (designed for programmatic remote control such as `ssh -T host "cd /proj && minar --rpc"`; clients should split frames on `\n`, not Unicode line separators, and use `--rpc` rather than REPL process exit codes for programmatic outcomes). Emits a `ready` notification on startup, streams `event` notifications (`post`, `think`, `tool_start`, `tool_end`, `title`, `need_human`, `done`, `note`; `done.text` and `turn` result `detail` may be `null`), and accepts methods `turn`, `steer`, `cancel`, `status`, `handoff`, `switch`, and `title` (`title` requires `params.text`; read via `status`). `steer`/`cancel`/`status` work mid-turn, and `cancel`/`status` also work during driver startup handshake and retry backoff. Concurrent `turn` calls are rejected with `-32001` (not queued), and JSON-RPC batch arrays are not supported (`-32600`).

- `--driver openai`: native OpenAI-compatible Chat Completions with reasoning (`reasoning_content` / `reasoning` / `reasoning_details`) + `Bash` tool via `curl` SSE (no extra link deps). Uses `--model`, `OPENAI_BASE_URL` (default `https://api.openai.com/v1`), optional `OPENAI_API_KEY`, and optional `OPENAI_REASONING_EFFORT`. A Bash command still running after `MINAR_BASH_TIMEOUT` seconds (default 120, range 1–86400) is moved to the background (not killed) and its pid and log path are returned to the model.
- `--resume [ID]`: with `ID`, resume that session in a fresh context window; without `ID`, list saved sessions as JSONL (`{"session","title","cwd","updated_at"}`, newest first).
- `--source`: print the embedded comment-stripped, whitespace-compacted `minar.c`
  so the agent can inspect its own runtime on demand via `Bash` (0 context cost otherwise).
- No `--model`: each agent's default model.
- `--handoff-at`: below 1 it is a fraction of the context window (`MINAR_CONTEXT_WINDOW` if set, else the window reported by the agent, else `200000` fallback — useful for `openai` or ACP agents that do not report window size, or to override any driver's reported window); 1 or more is an absolute token count. When context reaches it (at turn end **or mid-turn** during long multi-step turns), minar cancels cleanly and opens a fresh context window to continue seamlessly.
- `call`: generic host-tool RPC client invoked by the agent via `Bash` to call
  host tools over a local `AF_UNIX` socket (`MINAR_SOCK`, auto-injected with
  `MINAR_BIN`). Payloads are always passed on `stdin` (e.g. `minar call post <<'EOF'`);
  calls receive a synchronous JSON response (`{"ok":true,...}`) and non-query
  calls are logged to the JSONL transcript (`{"t":"host", ...}`):
  - `minar call post` — deliver a message (from `stdin`) to the user on `stdout`
    (ordinary assistant text is not displayed in the terminal; only `post` reaches
    the user).
  - `minar call done` — mark the turn finished & verified (optional evidence on
    `stdin`; requires at least one `post` in the current turn).
  - `minar call need_human` — non-blocking pause for a real user decision
    (question on `stdin`, asked visibly via `post` first; the user can answer
    anytime via mid-turn steering); the agent keeps working on unblocked tasks
    and only pauses for human input when truly blocked (returning control to the
    REPL or `--rpc` caller until the user replies).
  - `minar call title` — set the session title from `stdin` once the topic is
    clear (collapsed to one line, <=30 chars, trailing `./。` stripped, updates
    terminal title via OSC 0; at most 2 retitles after >=5 user messages, never
    overwrites a manual `/title`).
  - `minar call handoff` — request a fresh context window on the next turn.
  - `minar call status` — query live host session/context/token state as JSON.
  - All payloads on `stdin` are sent verbatim as strings; unknown tool names
    return `{"ok":false,"error":"unknown tool"}` (exit code 1).
  - If a turn ends without `done` or `need_human`, minar nudges the agent to keep
    working (capped at 2 consecutive no-tool nudges and 10 nudges total).
- Automatic recovery: when the agent crashes or stops with a turn error
  (outage, overload, quota exhaustion), minar retries indefinitely with
  exponential backoff (`1s → 2s → 4s → ... → 30m` cap with jitter, resetting
  to `1s` whenever an attempt completes a tool call; Ctrl-C or RPC `cancel` stops immediately)
  and opens a fresh context window via transcript handoff.
- Default mode (without `--rpc`): an interactive REPL (BSD `libedit`
  line editing, UTF-8/CJK backspace, persistent `~/.minar/history`, Tab completion,
  and inline ANSI status prompt preserving native terminal scrollback):
  - `/handoff [prompt]` — next message (or the prompt given) opens a new context window
  - `/switch <driver> [model]` — same, on another agent
  - `/title [text]` — view or manually set the session title (locks out agent retitling)
  - `/status` — session, title, cwd, transcript, driver, ctx, limits, and cumulative token usage (input/cached/output)
  - `/quit` (or Ctrl-D)
  - Any other `/...` input is rejected instead of forwarded to the agent.
- Mid-turn steering: in an interactive terminal, type a message (or `/status`) and press Enter while a turn is running to steer the active agent (`claude` sends `background_tasks` control_request + queued `user` frame so running commands background immediately; `openai` immediately detaches any running `Bash` command to the background with a log file and delivers the steer; `codex` `turn/steer`; `agy` mid-turn `session/prompt`).
- Ctrl-C in a turn sends the agent's own cancel and keeps the process;
  a second Ctrl-C sends it SIGTERM (third: SIGKILL). `SIGTERM`/`SIGHUP` to minar forwards `SIGTERM` to the child process group before exiting.

## Files

    ~/.minar/digest.md               global memory (agent checks/reads on demand via Bash)
    ~/.minar/projects/<name>.md      per-project notes (agent checks/reads on demand via Bash)
    ~/.minar/skills/<name>/SKILL.md  global Agent Skills (./.agents/skills/*/SKILL.md overrides; agent checks/reads via Bash)
    ~/.minar/sessions/<id>.jsonl     transcript: {"t":"meta|user|tool|assistant|host|title", ...}
    ~/.minar/history                 interactive REPL line history (libedit)

minar never writes the memory files; the agent maintains them with `Bash`.
A new window (handoff, `/switch`, `--resume`) gets no summary, only a pointer to
the transcript, which the agent reads back with `tail`/`rg`/`python3`.
Tool output over 32 KB is stored as its first and last 16 KB.

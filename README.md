# codex-chats

Read your local **Codex** (ChatGPT desktop / Codex CLI) chat history from the command line, in memory, without exporting anything. Built so an AI coding agent (e.g. Claude Code) can pick up the context of earlier work — decisions, rejected approaches, bugs found — before continuing a feature.

- Single static `codex-chats.exe` (~200 KB). No Python, .NET or other runtime.
- Reads plain `.jsonl` and zstd-compressed `.jsonl.zst` session files.
- Joins every segment of a long chat in order and skips duplicate copies (e.g. from migrations).
- Can merge several Codex folders in one run, e.g. Linux `~/.codex` plus a Windows drive mounted on a dual-boot PC.
- Prints only the conversation: user messages, assistant replies, optionally the agent's progress notes. Tool calls and command output are dropped.
- **Read-only. Never writes, caches or exports files.**
- Fast: a 77 MB chat (233 turns) reads in ~0.06 s with ~13 MB RAM; searching all chats takes well under a second.

## Install

Windows (prebuilt exe):
```powershell
git clone https://github.com/zORg-alex/codex-bridge.git $HOME\codex-chats
& $HOME\codex-chats\bin\codex-chats.exe --version
```
Linux / macOS (build, needs only `cc`):
```sh
git clone https://github.com/zORg-alex/codex-bridge.git ~/codex-chats && cd ~/codex-chats && sh ./build.sh
~/codex-chats/bin/codex-chats --version
```
Optionally add the `bin` folder to `PATH`, or set `CODEX_CHATS` to the full path of the binary. Tagged versions (`v*`) also publish the exe as a GitHub release asset.

## Usage

```
codex-chats [--home DIR]... <command> [options]

list  [--search TEXT] [--project TEXT] [--all]   chats, newest first
stats <chatId>                                     folder, turns, message/char counts, date range
read  <chatId> [--users] [--commentary] [--turns A-B] [--offset N] [--max N]
grep  <text> [--id chatId] [--project TEXT] [--users] [--commentary] [--all] [--limit N]
files <chatId>                                     the segment files behind a chat
handoff <chatId> <task|-> [--via app|exec] [--wake link|resume|none] [--if-busy wait|queue|fail] [--no-wait] [--timeout MIN] [--callback CMD] [--detach] [--from NAME] [--read-only] [--model M] [--codex PATH] [--verbose] [--dry-run]
--version
```

| Option | Meaning |
|---|---|
| `--home DIR` | Codex data folder. Repeat it to merge several folders (see below). Default: the folders in `CODEX_CHATS_HOMES`, else `%CODEX_HOME%`, else `%USERPROFILE%\.codex` (`$CODEX_HOME` / `~/.codex` elsewhere). |
| `--search TEXT` | Case-insensitive match on the chat title. |
| `--project TEXT` | Case-insensitive match on the chat's recorded working folder (e.g. `--project "shop app"`). Migrated chats may carry an older path, so prefer a distinctive word. |
| `--all` | Include automatic "Guardian review" chats (hidden by default). |
| `--users` | Only user messages — usually where decisions and corrections are. |
| `--commentary` | Also include the agent's intermediate progress notes. |
| `--turns A-B` | Only turns A..B (a turn starts at each user message; `--turns 7` for one). |
| `--max N` / `--offset N` | Paging for `read`, in bytes (default max 60000). When output is cut, stderr prints the next `--offset`. |
| `--limit N` | Max hits for `grep` (default 50). |

Example session:

```powershell
codex-chats list --project "shop app"
codex-chats grep "discount limit" --users
codex-chats stats 01a1e928-7f45-7981-8604-5f96b2f8fd1b
codex-chats read  01a1e928-7f45-7981-8604-5f96b2f8fd1b --users
codex-chats read  01a1e928-7f45-7981-8604-5f96b2f8fd1b --turns 4-8
```

### Several Codex folders

Chats may live in more than one Codex folder, for example on a dual-boot PC where Linux can see the Windows drive. Pass `--home` once per folder, or put the list in `CODEX_CHATS_HOMES` (separated by `;`, or also `:` outside Windows):

```sh
codex-chats --home ~/.codex --home /media/me/Windows/Users/me/.codex list --project "shop app"
export CODEX_CHATS_HOMES="$HOME/.codex;/media/me/Windows/Users/me/.codex"
```

- A chat continued on the other system is shown once, with the segments from every folder joined in time order.
- If the same session file exists in several folders, the copy from the earliest `--home` is used.
- Titles come from each folder's `session_index.jsonl`; a newer `updated_at` wins.
- `list` prints `# home N: <folder>` lines and a `home` column (`1`, `2`, `1+2`); `stats` adds a `homes:` line; `files` shows full paths. A folder without session files gives a warning instead of an error.

Output of `read` is Markdown: `## T<turn> <Role> · <UTC time>` headings followed by the message text.

## Handoff: send work to an existing Codex chat

`handoff` gives a task to the Codex chat that already knows the feature, so another agent (e.g. Claude Code) can delegate work that needs that chat's context or Codex-only tools, and get the result back.

```powershell
codex-chats handoff 01a269c2-a43b-7851-b0af-923886e9bf8a "Fix the failing retry test and commit."
Get-Content task.md -Raw | codex-chats handoff <chatId> -              # long or multi-line task on stdin
codex-chats handoff <chatId> - --detach --callback "notify.cmd"        # return at once; callback gets the report
```

**`--via app` (default)** goes through the Codex desktop app, so it works while the chat is open there and you can watch the turn live:
1. `codex queue --thread <chatId> --message <task>` queues the message for the chat.
2. Opening `codex://threads/wake/<chatId>` tells the app to run queued messages (`--wake link`, Windows default). `--wake resume` uses `codex queue --resume` on a local app-server daemon (default elsewhere); `--wake none` leaves it queued until the chat is next opened.
3. Each message carries a tag (`Handoff [hid-…]`). The tool watches the chat's session files for that `UserMessage`, takes its `turn_id`, and returns that turn's `task_complete` `last_agent_message`.

Before queueing, if the chat has a turn running (a `task_started` without its `task_complete`), the tool waits for it to finish (`--if-busy wait`, default). The Codex app steers a message queued mid-turn into the running turn, which derails that work. `--if-busy queue` sends anyway; `--if-busy fail` gives up. A message the user is still typing can't be detected. `--timeout MIN` (default 120); `--no-wait` returns after queueing. The turn uses the chat's own model and sandbox settings.

**`--via exec`** runs `codex exec resume <chatId> -` headless in the chat's recorded folder (no app needed). Sandbox `workspace-write` unless `--read-only`; `--model M` overrides the model. Fails with "already has an active writer" while the Codex app has the chat loaded.

Common options:
- The task is wrapped in a short header naming the sender (`--from NAME`) and asking for a final report.
- Output: the report on stdout; exit 0 on success, 1 on failure, timeout or abort. A turn Codex ends with an error (for example, a model the account cannot use) is a failure, and the error text is the report. Progress stays in memory (shown with `--verbose`; on `exec` failures the last 4 KB of Codex's log are included).
- `--callback CMD`: afterwards runs `CMD` through the shell (`cmd /c` / `sh -c`) with the report on stdin and `CODEX_HANDOFF_CHAT`, `CODEX_HANDOFF_TITLE`, `CODEX_HANDOFF_FOLDER`, `CODEX_HANDOFF_EXIT` set.
- `--detach` (needs `--callback`): runs the whole handoff in a background process and returns immediately.
- `--dry-run` prints what would run, without running it.
- Codex CLI lookup: `--codex PATH`, `%CODEX_EXE%`, `codex` on `PATH`, then the desktop app's bundled `%LOCALAPPDATA%\OpenAI\Codex\bin\*\codex.exe` (newest).
- From Windows PowerShell 5.1, pass tasks containing `"` through stdin (`-`): 5.1 does not escape embedded quotes for native programs.

## How Codex stores chats (as of late 2026)

- `sessions/YYYY/MM/DD/` and `archived_sessions/` hold `rollout-<timestamp>-<chatId>.jsonl[.zst]`.
- Long chats continue in further segment files `rollout-<timestamp>-<chatId>_<segmentId>.jsonl[.zst]`; each segment has different messages. The first UUID after the timestamp is the chat id.
- Line 1 of each file is `session_meta` (chat id, working folder). Messages are `event_msg` lines: `item_completed` with item type `UserMessage` / `AgentMessage` (`phase: "commentary"` marks progress notes), or the older `user_message` / `agent_message`.
- `session_index.jsonl` maps chat ids to titles; the last row for an id wins.
- Turn boundaries are `event_msg` lines `task_started` (with `turn_attribution.turn_trigger`: `composer`, `queue`, ...) and `task_complete` (with `last_agent_message`).

This is an undocumented format and may change between Codex versions; the fixtures in `tests/` pin the behaviour this tool relies on.

## Build

Needs only a C11 compiler; the zstd 1.5.7 decoder is vendored under `src/zstd`.

```sh
sh ./build.sh            # native build -> bin/codex-chats (or .exe under MinGW/MSYS)
sh ./build.sh windows    # cross-compile from Linux -> bin/codex-chats.exe (x86_64-w64-mingw32-gcc)
CC="zig cc" sh ./build.sh
```
With MSVC (Visual Studio / Build Tools 2022): run `build.cmd` (finds `vcvars64.bat` itself; object files go to `%TEMP%` and are removed).

## Test

```sh
bash tests/run.sh bin/codex-chats.exe     # Git Bash on Windows, or any POSIX shell
UPDATE=1 bash tests/run.sh bin/codex-chats   # regenerate expected output after an intended change
```
Fixtures are synthetic (no real chat content); `tests/fixtures/codex2` is a second Codex folder for the multi-folder tests. GitHub Actions builds on Linux, runs the tests on Linux and on a Windows runner (both the fresh build and the committed `bin/codex-chats.exe`), and attaches the exe to a release for `v*` tags.

## Claude skill

`skill/SKILL.md` is the matching Claude skill ("codex-bridge", `/codex-bridge`): how an agent should find the right chat, read it efficiently, summarise decisions and mistakes, and hand a task off to a Codex chat. Add it to your Claude account so it syncs to Claude Code on every machine.

## Layout

```
bin/codex-chats.exe     prebuilt Windows x64 binary (static)
src/codex_chats.c       the tool
src/zstd/               vendored zstd decoder (BSD, see src/zstd/LICENSE)
tests/                  fixtures, expected output, run.sh
skill/SKILL.md          Claude skill
build.sh                build script (gcc/clang/zig/MinGW)
build.cmd               build script (MSVC)
.github/workflows/      CI + release
```

## License

MIT (see `LICENSE`). zstd is © Meta Platforms, Inc., BSD licence (`src/zstd/LICENSE`).

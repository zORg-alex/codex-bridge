# codex-chats

Read your local **Codex** (ChatGPT desktop / Codex CLI) chat history from the command line, in memory, without exporting anything. Built so an AI coding agent (e.g. Claude Code) can pick up the context of earlier work — decisions, rejected approaches, bugs found — before continuing a feature.

- Single static `codex-chats.exe` (~200 KB). No Python, .NET or other runtime.
- Reads plain `.jsonl` and zstd-compressed `.jsonl.zst` session files.
- Joins every segment of a long chat in order and skips duplicate copies (e.g. from migrations).
- Prints only the conversation: user messages, assistant replies, optionally the agent's progress notes. Tool calls and command output are dropped.
- **Read-only. Never writes, caches or exports files.**
- Fast: a 77 MB chat (233 turns) reads in ~0.06 s with ~13 MB RAM; searching all chats takes well under a second.

## Install

```powershell
gh repo clone codex-chats $HOME\codex-chats        # your private copy
& $HOME\codex-chats\bin\codex-chats.exe --version
```
Optionally add `$HOME\codex-chats\bin` to `PATH`, or set `CODEX_CHATS` to the full exe path. Tagged versions (`v*`) also publish the exe as a GitHub release asset.

## Usage

```
codex-chats [--home DIR] <command> [options]

list  [--search TEXT] [--project TEXT] [--all]   chats, newest first
stats <chatId>                                     folder, turns, message/char counts, date range
read  <chatId> [--users] [--commentary] [--turns A-B] [--offset N] [--max N]
grep  <text> [--id chatId] [--project TEXT] [--users] [--commentary] [--all] [--limit N]
files <chatId>                                     the segment files behind a chat
--version
```

| Option | Meaning |
|---|---|
| `--home DIR` | Codex data folder. Default `%CODEX_HOME%`, else `%USERPROFILE%\.codex` (`$CODEX_HOME` / `~/.codex` elsewhere). |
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

Output of `read` is Markdown: `## T<turn> <Role> · <UTC time>` headings followed by the message text.

## How Codex stores chats (as of late 2026)

- `sessions/YYYY/MM/DD/` and `archived_sessions/` hold `rollout-<timestamp>-<chatId>.jsonl[.zst]`.
- Long chats continue in further segment files `rollout-<timestamp>-<chatId>_<segmentId>.jsonl[.zst]`; each segment has different messages. The first UUID after the timestamp is the chat id.
- Line 1 of each file is `session_meta` (chat id, working folder). Messages are `event_msg` lines: `item_completed` with item type `UserMessage` / `AgentMessage` (`phase: "commentary"` marks progress notes), or the older `user_message` / `agent_message`.
- `session_index.jsonl` maps chat ids to titles; the last row for an id wins.

This is an undocumented format and may change between Codex versions; the fixtures in `tests/` pin the behaviour this tool relies on.

## Build

Needs only a C11 compiler; the zstd 1.5.7 decoder is vendored under `src/zstd`.

```sh
sh ./build.sh            # native build -> bin/codex-chats (or .exe under MinGW/MSYS)
sh ./build.sh windows    # cross-compile from Linux -> bin/codex-chats.exe (x86_64-w64-mingw32-gcc)
CC="zig cc" sh ./build.sh
```
MSVC is not supported (uses `dirent.h`); use MinGW, MSYS2, zig or WSL.

## Test

```sh
bash tests/run.sh bin/codex-chats.exe     # Git Bash on Windows, or any POSIX shell
UPDATE=1 bash tests/run.sh bin/codex-chats   # regenerate expected output after an intended change
```
Fixtures are synthetic (no real chat content). GitHub Actions builds on Linux, runs the tests on Linux and on a Windows runner (both the fresh build and the committed `bin/codex-chats.exe`), and attaches the exe to a release for `v*` tags.

## Claude skill

`skill/SKILL.md` is the matching Claude skill ("codex-chat-history"): how an agent should find the right chat, read it efficiently and summarise decisions and mistakes. Add it to your Claude account so it syncs to Claude Code on every machine.

## Layout

```
bin/codex-chats.exe     prebuilt Windows x64 binary (static)
src/codex_chats.c       the tool
src/zstd/               vendored zstd decoder (BSD, see src/zstd/LICENSE)
tests/                  fixtures, expected output, run.sh
skill/SKILL.md          Claude skill
build.sh                build script
.github/workflows/      CI + release
```

## License

MIT (see `LICENSE`). zstd is © Meta Platforms, Inc., BSD licence (`src/zstd/LICENSE`).

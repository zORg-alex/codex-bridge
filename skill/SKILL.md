---
name: codex-bridge
description: Read past Codex/ChatGPT coding chats from ~/.codex in memory to recover decisions, mistakes and open items before continuing work on a feature in any project, and hand a task off to an existing Codex chat (codex-chats handoff) when the user asks to send work to Codex or work needs the Codex chat that built a feature.
---

# Reading previous Codex chats for context

Use when the user asks to continue or change a feature that was worked on earlier in Codex/ChatGPT, or asks what was decided or tried before. Goal: recover decisions made, approaches rejected and mistakes found, without the user exporting anything.

## Disk hygiene: leave nothing behind
The user dislikes stray files (screenshots, one-off scripts, exports, backups) piling up.
- Read in memory by default; pipe tool output instead of saving it.
- A small temporary file is fine when it genuinely helps, but only in the system temp folder (`%TEMP%` / `$TMPDIR`), never in the project or Codex folders, and delete it before finishing.
- Never create transcript exports, extracted copies of session files, or backups.
- Anything meant to persist (a summary, a decision log) goes only where the user agrees: an existing repo doc or a claude.ai Project doc. Ask first.
- Before finishing, confirm you left no new files besides what the user asked for (say so in one line if you created and removed temp files).

## Get the tool
`codex-chats` lives in the user's public GitHub repo `zORg-alex/codex-bridge` (formerly codex-chats-cli-reader) (static Windows exe in `bin/` and in the Releases, sources, docs, tests, this skill in `skill/SKILL.md`). Several copies can exist and an old one may come first. Check `--version` on each one you find and use the newest; `handoff` needs 1.3.0+, and 1.3.1+ reports failed Codex turns correctly. If a copy has no `handoff`, that copy is old: this skill CAN send tasks, so keep looking. Look here:
1. `$CODEX_CHATS` env var (full path to the binary).
2. `codex-chats` on `PATH`.
3. `~/codex-chats/bin/codex-chats[.exe]` (Windows: `$HOME\codex-chats\bin\codex-chats.exe`), or `~/Development/codex-chats-cli-reader/bin/codex-chats`.
4. A local clone: on the user's main Windows PC it is `C:\Shared\Documents\Projects\codex-chats-cli-reader` (exe in `bin\`).
5. Not found or all too old: ask the user before installing, then `git clone https://github.com/zORg-alex/codex-bridge.git ~/codex-bridge` (the Windows exe is committed in `bin/`).
On Linux/macOS only the Windows exe is committed, so build it in the clone: `sh ./build.sh` (needs `cc`); also rebuild when the clone has a source update but `bin/codex-chats` is older. On Windows with MSVC: `build.cmd`.
If the newest binary is still below 1.3.1, suggest `git pull` in the clone (and rebuild on Linux/macOS).

Run `codex-chats --help` once if unsure of options. Reference:
```
codex-chats list  [--search TEXT] [--project TEXT] [--all]    # newest first; Guardian reviews hidden unless --all
codex-chats stats <chatId>                                     # folder, turns, sizes, date range
codex-chats read  <chatId> [--users] [--commentary] [--turns A-B] [--offset N] [--max N]
codex-chats grep  <text> [--id chatId] [--project TEXT] [--users] [--all] [--limit N]
codex-chats files <chatId>
```
```
codex-chats handoff <chatId> <task|-> [--via app|exec] [--if-busy wait|queue|fail] [--no-wait] [--timeout MIN] [--callback CMD] [--detach] [--from NAME] [--dry-run]
```
`--home DIR` overrides the Codex folder (default `%CODEX_HOME%` or `~/.codex`); repeat it to merge several folders, or set `CODEX_CHATS_HOMES` to a `;`-separated list. With several folders, `list` shows a `home` column (`1+2` = segments in both) and the first `--home` wins duplicate session files. `read` prints at most 60000 bytes per call; when cut, stderr gives the next `--offset`. Turn numbers (`T12`) count user messages; cite them.

## Several machines or a dual-boot PC
Chats for one project may be split between Codex folders (e.g. Windows `C:\Users\<user>\.codex` and Linux `~/.codex`; on a dual-boot PC Linux can usually read the Windows drive under `/media/<user>/...`). Before concluding a chat doesn't exist, check whether another Codex folder is reachable and pass each one: `--home ~/.codex --home <other>/.codex`. Codex on one system can't see the other's chats, so a feature may continue in a new chat there.

## Steps
1. **Scope to the project.** Use the current repo/folder name (or a distinctive word from it) with `list --project <word>`. Chats migrated from another machine may record an older path; if the list looks incomplete, try other words or `list` without the filter and judge by titles.
2. **Find the chat(s)** for the feature: `list --search <word>`; if titles don't reveal it, `grep <keyword> --project <word> --users --limit 20`. A feature often spans several chats. If two candidates are equally likely, ask the user once.
3. **Size it:** `stats <id>`.
4. **Read the user side first:** `read <id> --users`, paging with `--offset` until done. User messages carry decisions, corrections, complaints and "that broke" reports.
5. **Read assistant replies selectively:** `read <id> --turns A-B` around turns with decisions, bugs, constraints or "done" reports; `grep <term> --id <id>` to jump to topics. Add `--commentary` only to see the agent's step-by-step reasoning about a failure.
6. **Cross-check** with the project's own docs (`AGENTS.md`, `CLAUDE.md`, `README*`, `TODO*`, `FOLLOW_UPS*`, `IMPLEMENTATION*`, `docs/`, feature docs) and `git log --oneline -- <paths>` to see what was actually implemented and what is still open.
7. **Summarize** concisely: feature goal; decisions and why; approaches rejected; bugs/mistakes found and their fixes; platform constraints learned; current state and open items; files/modules involved. Cite chat title + turn numbers + dates, and flag anything that exists only in chat and not in the docs.
8. Offer (don't auto-do) to record durable findings in the repo docs or a claude.ai Project doc (`Projects` tool, e.g. `claude/history/<feature>.md`) — only with the user's OK.

## Handing work to a Codex chat
Use when the user asks to send a task to Codex, or work needs the Codex chat that built a feature (its context or Codex-only tools). Needs version 1.3.0+ (see "Get the tool" if yours has no `handoff`).
1. Find the chat as in Steps 1–2 and confirm with the user which chat gets the task, unless they named it. Say what you will send.
2. Write a self-contained task: goal, what is known (files, symptoms, what you already ruled out), what "done" means, and how to verify. Codex runs non-interactively and cannot ask questions.
3. `codex-chats handoff <chatId> --dry-run "<task>"` once if unsure what will run (folder, sandbox, Codex path).
4. Send it with the task on stdin (safe for quotes and non-ASCII text), from the Bash tool with a heredoc: `codex-chats handoff <chatId> - --from "Claude Code" <<'EOF' ... EOF`. The default `--via app` queues the message in the Codex desktop app (`codex queue` + `codex://threads/wake/<id>`): it works while the chat is open there, the user sees it live, and it runs with the chat's own settings. A message queued while a turn is running gets steered into that turn and derails it, so by default (`--if-busy wait`) the tool waits for the running turn to finish before queueing. It cannot see a message the user is still typing, so when the user is active in that chat, ask before sending. `--via exec` is the headless fallback (no app; `--read-only` / `--model` apply), but it fails while the app has the chat loaded ("already has an active writer").
5. It waits for that turn to finish (up to `--timeout`, default 120 min), which can take many minutes: run it as a background command (`run_in_background`) so its exit notifies you; that is your callback. `--callback CMD` (report on stdin, `CODEX_HANDOFF_*` env vars) is for other consumers; `--detach` needs `--callback` and returns immediately; `--no-wait` only queues.
6. Exit code 0 means Codex finished; 1 means it failed, was aborted or timed out, with the reason printed. "Codex could not run the task: The '...' model is not supported" means the chat is set to a model this account or Codex version cannot use: nothing was done, so do not wait or resend. Ask the user to pick another model in that chat or update the Codex app. Versions before 1.3.1 show this as "(Codex finished the turn without a final message)".
7. The report is Codex's own claim: check `git log`/diff in its folder before telling the user it is done. On timeout, read the chat (`read <id> --turns N`) to see where it stands.

## No shell on the machine (Cowork with remote-device file tools only)
1. `get_device_info`; if the Codex folder (e.g. `C:\Users\<user>\.codex`) or the folder holding the codex-chats repo isn't connected, `device_request_folder_access` for it.
2. Stage the repo's `build.sh` and `src/` files into the cloud workspace and build there (`./build.sh`, Linux `cc`).
3. Stage `.codex/session_index.jsonl`; `device_list_dir` recursive on `.codex/sessions` and `.codex/archived_sessions`; stage only files whose names contain the target chat id (batch small ones, stage files >60 MB alone; stage budget ~50 s; retry a timeout alone once). Staging keeps the folder layout; copies live only in the ephemeral cloud workspace.
4. Run the Linux build with `--home <staged .codex>` and follow Steps 2–8.

## Fallback when the repo isn't reachable (Python)
Slower but needs no build. Requires Python 3.14+ (`compression.zstd`) or `pip install zstandard`. Write it to the system temp folder, run it, delete it afterwards. Find the chat id from `~/.codex/session_index.jsonl` (last row per id = title; check each Codex folder), then pass every file under `~/.codex/sessions` and `~/.codex/archived_sessions` whose name contains that id (from every Codex folder; the first copy given of a duplicate file name wins):
```python
# python reader.py FILE... [--users] [--commentary] [--turns A-B]
import sys, json, io, re, os
a=sys.argv[1:]; fl=lambda f: f in a
rng=next((tuple(map(int,x.split('-'))) for x in a if re.fullmatch(r'\d+-\d+',x)),None)
files={}
for p in (x for x in a if not x.startswith('--') and not re.fullmatch(r'\d+-\d+',x)):
    files.setdefault(os.path.basename(p).removesuffix('.zst'), p)   # skip duplicate copies
def zopen(p):
    try:
        from compression import zstd; return zstd.ZstdFile(p)
    except ImportError:
        import zstandard; return zstandard.ZstdDecompressor().stream_reader(open(p,'rb'))
def lines(p):
    raw = zopen(p) if p.endswith('.zst') else open(p,'rb')
    for l in io.TextIOWrapper(raw, encoding='utf-8-sig', errors='replace'):
        if '"event_msg"' in l[:256]:
            try: yield json.loads(l)
            except ValueError: pass
msgs=[]; seen=set()
for k in sorted(files):
    comp=[]; leg=[]
    for e in lines(files[k]):
        p=e.get('payload') or {}; t=p.get('type'); ts=e.get('timestamp','')[:16].replace('T',' ')+'Z'
        if t in('user_message','agent_message') and isinstance(p.get('message'),str):
            leg.append(('User' if t=='user_message' else 'Assistant',ts,p['message'])); continue
        it=p.get('item') or {}
        r={'UserMessage':'User','AgentMessage':'Assistant'}.get(it.get('type'))
        if t!='item_completed' or not r or it.get('id') in seen: continue
        seen.add(it.get('id')); c=it.get('content')
        c=c if isinstance(c,str) else '\n'.join(x.get('text','[non-text content]') for x in (c or []) if isinstance(x,dict))
        if r=='Assistant' and it.get('phase')=='commentary': r='Commentary'
        if c.strip() or r=='User': comp.append((r,ts,c.strip() or '[no text]'))
    msgs+=comp or leg
turn=0
for r,ts,c in msgs:
    turn+= r=='User'
    if (r=='Commentary' and not fl('--commentary')) or (fl('--users') and r!='User') or (rng and not rng[0]<=turn<=rng[1]): continue
    c=re.sub(r'[\x00-\x08\x0b-\x1f\x7f]','?',c.replace('\r\n','\n').replace('\r','\n')); sys.stdout.write(f'## T{turn} {r} · {ts}\n\n{c}\n\n')
```

## Codex data format (for debugging)
- Titles in `session_index.jsonl` (rows `{id, thread_name, updated_at}`; last row per id = current title).
- Transcripts: `sessions/YYYY/MM/DD/` and `archived_sessions/`, files `rollout-<timestamp>-<chatId>.jsonl[.zst]`. Long chats continue in SEGMENTS `rollout-<ts>-<chatId>_<segmentId>.jsonl[.zst]`, each with different messages; read all in filename (= time) order. First UUID after the timestamp = chat id. Line 1 is `session_meta` (id, cwd).
- Messages are `event_msg` lines: `item_completed` with item type `UserMessage`/`AgentMessage` (`phase: commentary` = progress notes), or legacy `user_message`/`agent_message`.
- "Guardian review" chats are automatic safety checks — ignore. Import/migration folders may hold duplicate copies; the tool reads each segment name once.
- The format is undocumented. If output looks wrong after a Codex update, run the repo's tests (`tests/run.sh <exe>`) and check `codex-chats files <id>`.
- ChatGPT chats inside Codex app projects (sidebar entries with `kind: "chatgpt"`, ids like `6ad130c6-20f8-83eb-...`) are NOT stored locally: no rollout file, no `session_index.jsonl` row, so `list`/`grep` cannot find them. Their titles appear only in the app's cached thread lists inside `thread_history_1.sqlite` (`"kind":"chatgpt"...,"title":"..."`), plus any excerpt another Codex session fetched with the app's thread-reading tool (limited turns and characters). If the user names a chat the tool can't find, check that file for the title (`grep -a`, read-only) to confirm it is a ChatGPT chat, say so, and ask the user to paste or share its content (or open it in Codex and have Codex summarise it). Don't keep hunting through other Codex files.

## Known projects
- GMT Beauty App (PC "zorgs-asusduopro", dual boot). Windows: project `C:\Development\GMT Beauty App`, Codex chats in `C:\Users\zorg-\.codex`. Linux Mint: same project at `/media/zorg/Slop10/Development/GMT Beauty App` (the Windows drive), Windows Codex chats at `/media/zorg/Slop10/Users/zorg-/.codex`; use `--home ~/.codex --home /media/zorg/Slop10/Users/zorg-/.codex`. Project layout: repo `gmt-beauty-app\` with `AGENTS.md`, `TODO.md`, `FOLLOW_UPS.md`, `IMPLEMENTATION.md`, `DEPLOYMENT.md`, `PROFESSIONAL_CUSTOMERS.md`, `docs\*.md`. Use `--project "gmt"` (older chats recorded `GMTBeautyApp`). Big chats: Prof Registration (~176 MB segment), Creating GMT BEAUTY app (250 turns), Secret Sale (233 turns; related: Plan Shopify store testing).

## Notes
- Context budget: a big chat can be ~60k chars of user text and ~150k of assistant text. Page and select; don't dump everything.
- The exe reads a 77 MB chat in well under a second with ~15 MB RAM.

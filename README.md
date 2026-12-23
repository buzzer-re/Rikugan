# Rikugan (六眼)

Rikugan is a reverse-engineering agent that lives inside IDA Pro and Binary Ninja. It is a native C++ plugin with its own reversing tools, prompts, modes, skills and chat panel, and since 2.0 its agent runs on [omc](https://github.com/buzzer-re/Oh-My-C).

![Rikugan in Binary Ninja](assets/binja_showcase.png)

![Rikugan in IDA Pro](assets/ida_showcase.png)

[Documentation](https://rikugan.reversing.codes/docs.html) | [Architecture](https://rikugan.reversing.codes/ARCHITECTURE.html) | [Issues](https://github.com/buzzer-re/Rikugan/issues)

## Install

The installer downloads the latest release and puts the prebuilt plugin into every host it finds, IDA Pro, Binary Ninja or both. On Linux and macOS:

```bash
curl -fsSL https://raw.githubusercontent.com/buzzer-re/Rikugan/main/install.sh | bash
```

On Windows, in PowerShell:

```powershell
irm https://raw.githubusercontent.com/buzzer-re/Rikugan/main/install.ps1 | iex
```

To build from source, `build.sh` (Linux and macOS) or `build.ps1` (Windows) makes the same packages in `dist/`, and `install.sh --from dist` (`install.ps1 -From dist`) installs them. [DEVELOPMENT.md](DEVELOPMENT.md) lists the toolchains.

```bash
git clone --recursive https://github.com/buzzer-re/Rikugan
git clone https://github.com/buzzer-re/Oh-My-C ohmyc     # omc, next to Rikugan
cd Rikugan && ./build.sh && ./install.sh --from dist
```

## Connecting a model

Open the panel (Ctrl+Shift+I in IDA, the Rikugan icon in Binary Ninja's sidebar) and follow Connect a model. You can sign in with a subscription you already pay for (Claude, ChatGPT/Codex, Gemini, GitHub Copilot and many more), paste an API key, or point Rikugan at a local server such as Ollama, LM Studio or llama.cpp. The model works right away, with no restart, and Ctrl+M switches the model and thinking level later. Settings → Provider also takes API keys, and its + button adds a custom connection to any OpenAI-compatible, Anthropic or Ollama endpoint.

If you already use the omc command-line agent, tick "Also use the logins of the omc command-line agent" and Rikugan shares its logins. Rikugan can also share a Claude Code or Codex CLI login ("Use my Claude Code / Codex login", or the checkbox in Settings → Provider) after you confirm. 

## Is this another MCP client?

No. Rikugan is an agent/harness built to live inside your disassembler. It does not reach the database through an MCP server: the agent runs inside the plugin with Rikugan's own role prompt ([source](prompts/system/base.md)) and works on the database through Rikugan's native tools, so there is no external client to switch to.

Each message runs a full agent loop. The answer streams as the model writes it, and the tools it calls run natively inside IDA or Binary Ninja, in parallel where that is safe. Retries and compaction happen on their own, the agent can stop to ask you a question, plan mode covers multi-step work, and you can queue messages while it runs. Rikugan is an assistant for your own analysis, and it does the whole job only when you ask it to. Press Ctrl+Shift+I and the chat is there.

## Features

Rikugan has more than 60 tools for navigation, the decompiler, disassembly, cross-references, strings, annotations, types and scripting, plus each host's own IL or microcode. It always asks before it runs a script and never runs the target binary. The [docs](https://rikugan.reversing.codes/docs.html) list every tool.

### Exploration

Rikugan explores a binary the way coding agents explore a codebase. The orchestrator maps the binary first (imports, exports, strings and the functions that matter), then spawns isolated subagents that analyze it in parallel. Each one reports back, and the orchestrator puts their findings together.

|![Three subagents running side by side, with the agents panel open](assets/subagents_example_3.png)|
|:--:|
|Three subagents map the config, the C2 protocol and the persistence in parallel, followed live in the agents panel (Ctrl+J)|

### Natural-language patches (experimental)

With `/modify` you describe the change you want in plain English. Rikugan explores the binary for context and applies the patches, then asks whether to keep them.

|![A maze game patched with /modify](assets/maze_solve.gif)|
|:--:|
|`/modify make this maze game easy, let me pass through walls`|

### Deobfuscation (experimental, Binary Ninja)

The `/deobfuscation` skill starts plan mode and uses Binary Ninja's IL read and write primitives to recognize and remove control-flow flattening, opaque predicates, MBA expressions and junk code.

|![Control-flow flattening removed with /deobfuscation](assets/cff_remove_example.gif)|
|:--:|
|~3x speed of the workflow, original process took ~4:30 min (Old Rikugan 1.X version)|

### Goals

`/goal <objective>` keeps Rikugan working on its own, turn after turn, until it has checked that the objective is met. An objective can be to recover a struct and type every function that uses it, or to name a whole subsystem. The panel shows the goal and the time spent on it, with Pause and Clear. Database changes still ask first unless you allowed them for the chat, and in IDA the decompiler redraws as each change lands.

### Files, the shell and the web

The agent can read, write and edit files, search them, run shell commands, search the web and keep a todo list, so a session can end with scripts, notes and patches next to the annotations. It works in a scratch folder per database and can reach the binary's folder by path. Each kind of access (reading, writing, editing, the shell) asks the first time in a chat, and you can allow it once, allow it for the chat and its subagents, or deny it. Settings can allow files or shell commands without asking. `/undo` reverts database changes but not file changes, and none of these tools run in a sandbox. A hostile sample can try to steer any agent through prompt injection, so think twice before you allow the shell for a sample you don't trust.

### The panel

Every turn shows as a timeline of the model's thinking, its tool calls, subagents with their live progress, and permission and plan cards. Click an address or a symbol to jump there, and undo a database change from its own row. The strip above the timeline shows what Rikugan is doing, its todo list and the goal it works toward. Ctrl+K opens every command, Ctrl+M the model and thinking level, and Ctrl+J the agents, which you can steer or stop. Chats are named after their first exchange, and the colours follow the host's light or dark theme. You can paste or drop images and files into the message box, and each chat keeps the message you have not sent yet.

Type `@` to bring part of the database along with a message. Pick what to bring (a function's information, its pseudocode, its disassembly, its callers and callees, your selection, a finding or an artifact), then the function, filtered as you type its name, so `@xrefs:decr` finds `decrypt_config`. Typing a name right after the `@`, as in `@rc4`, finds the function directly.

|![The @ list after @xrefs:decr, offering decrypt_config and decrypt_string](docs/releases/v2.1.0/mentions.png)|
|:--:|
|`@xrefs:` lists the functions, filtered by the name you type|

The expand button in the panel's header (in Binary Ninja, also Plugins → Rikugan → Open in Full Window) turns Rikugan into a full-window view, with the chat in a tab beside the disassembly and the chats of every open database listed at its right. The same button puts it back. In Binary Ninja, the sidebar's Open in pane puts the panel beside the disassembly.

### Several databases and rooms

In Binary Ninja, ask Rikugan to open another file and it opens it in a new tab once you agree. The agent can then read any open tab with its analysis tools, or hand a subagent the work there, to compare two builds or to look something up in a library. In the full-window view the chat list shows the chats of every tab, so you can move between them.

Chats also talk to each other, those of Binary Ninja's tabs and those of every other IDA and Binary Ninja running Rikugan on your computer. Each chat in a room has a handle such as `amber-fox`. An agent asks another chat or another database a question, or posts in a shared room such as `#loader-family`, and every chat invited to the room receives it, whichever app it is in, and answers from its own binary. A chat that is closed opens again to take the message. Each message shows as a card in the chats it leaves and reaches. On the Rooms page you start a room and pick its chats from every app, or invite them all, and you see every room as a conversation, with who is typing; you can post there yourself to ask every chat in the room at once.

|![The Rooms page: dropper.exe and payload.dll answering in #loader-family, with payload.dll typing](docs/releases/v2.1.0/rooms.png)|
|:--:|
|Two stages of a loader compare their config handling in a room|

### Findings, artifacts and memory

Each database keeps a notebook of what Rikugan established about the binary: what a function does, a structure's layout, a key, an IOC. A second, read-only agent checks every new finding against the binary and marks it verified or rejected with its reason. The Findings page lists them with their status, and each one shows as a card in the chat.

What Rikugan makes for you to keep, such as a report, a YARA rule, a script or bytes carved out of the binary, is saved as an artifact with its SHA-256. The Artifacts page shows each one in its own way and lets you copy or export it.

|![The Findings page: five findings, verified, rejected, verifying and draft, with the verifier's reason](docs/releases/v2.1.0/findings.png)|
|:--:|
|Every finding is checked by a second agent that only reads the database|

Rikugan also saves notes to `RIKUGAN.md` next to your database, and the next session starts from them.

### Skills and MCP

Rikugan ships with 12 skills, and you can add your own in `~/.rikugan/omc/agent/skills/`. Settings → MCP adds MCP servers. In Binary Ninja, Rikugan can also use Binary Ninja's own MCP server (Plugins → MCP → Start Server). It looks for the server whenever a database shows, so it finds one you start later, and Settings → MCP → Address points it at another address. When the server answers, the panel offers its tools, and the MCP button in the header turns them on and off. While they are on, they take the place of Rikugan's analysis tools for that database, and `/undo` cannot revert their changes. omc's session commands work here too, among them `/btw` for a side question while a turn runs, `/compact`, `/handoff`, `/retry` and `/export`.

### Profiles

Profiles let you shape the agent around your analysis. A profile decides which data the model can read and which tools it can use, including omc's own such as `bash` or `web_search`, and you can write your own rules to filter data. Its IOC filters apply to every tool result the model sees, whether it comes from an analysis tool, a file, the shell, web search or an MCP server. A profile you switch in Settings applies to open chats at once, and a chat in the middle of a run takes it when the run ends.

![A profile in Settings: hidden metadata, IOC filters, custom rules and denied tools](assets/profile.png)

## What changed in 2.0

Rikugan 2.0 is a native rewrite for IDA Pro and Binary Ninja on Linux, macOS and Windows, with omc as its new backend, and it updates itself from the GitHub releases. Some things went away with the Python version: Rikugan's own provider layer (omc covers far more providers and logins), encrypted API keys (credentials now sit in Rikugan's settings folder, readable only by you on Linux and macOS), importing Claude Code and Codex skills and MCP servers, the research-note reviewer chain, resuming a cancelled mode, the `allowed_tools` skill setting and undoing file writes. Chats and settings from 1.x are not migrated. The [release notes](docs/releases/v2.0.0.md) list everything that is new.


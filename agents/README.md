# MackyGames agents

Experts by area. **Single source** for Claude Code and Antigravity: each agent is `agents/<name>/SKILL.md` (frontmatter `name`, `description`, `model`).

| Tool | How it sees them | How they are used |
|---|---|---|
| Claude Code | `macky-core/.claude/agents` → `agents/` (sessions in macky-core) and `~/.claude/agents/macky` → `.claude/agents` (sessions in the games) | Subagent: `Agent` with `subagent_type: "<name>"`; uses the `model` from the file |
| Antigravity | `.agents/skills.json` (macky-core workspace) and `~/.gemini/config/skills.json` (all workspaces), both point to this folder | Skill: the agent loads it from its description, or `agent(prompt, type_name="self")` with the skill; Antigravity ignores `model` |

Each agent ends its answer with a `KB-PENDIENTE:` block; the `tools/hooks/kb_pendientes.py` hook collects it for `curador-kb`.

**Adding or changing an agent:** edit it only here (never a copy in `~/.claude`, `~/.gemini` or another repo). The body follows the same mold as the others: ground (files), what to read first (`kb get …`), its own rules, and the common rules and return format at the end. Add its row below and check that the frontmatter is valid YAML.

## DirectX versions

| Agent | Model | What for |
|---|---|---|
| `dx-ddraw-d3d7` | sonnet | DirectDraw and Direct3D 1–7 expert in macky-core |
| `dx-d3d8` | opus | Direct3D 8 expert for macky-core. Today D3D8 does not exist |
| `dx-d3d9` | opus | Direct3D 9 on Metal 4 expert in macky-core |
| `dx-d3d10-11` | opus | Direct3D 10 and 11 expert for macky-core. Not implemented today; design decided |
| `dx-dxgi-d3d12` | opus | DXGI and Direct3D 12 expert in macky-core |

## CPU and Windows

| Agent | Model | What for |
|---|---|---|
| `cpu-x86` | opus | Expert in macky-core's 32-bit x86 CPU translation |
| `cpu-x64` | opus | Expert in the x64 executor |
| `win32-fidelidad` | sonnet | Expert in macky-core's 32-bit Win32 shims |
| `re-exe` | opus | Expert in reverse engineering a game's original executable with Ghidra |

## Performance and caches

| Agent | Model | What for |
|---|---|---|
| `prep-y-cache` | sonnet | Expert in macky-core's first-run preparation and caches |
| `medidor` | sonnet | Measures performance in MackyGames before and after a change |

## Testing and flow

| Agent | Model | What for |
|---|---|---|
| `triaje-sintomas` | haiku | Takes a log, a crash or the description of a symptom from any MackyGames game, cross-checks it with docs/sintomas.md and the KB, and says what it is, which repo and which agent it belongs to, and which row to add |
| `probador-en-vivo` | haiku | Runs a MackyGames game with a script or a specific path |
| `integrador` | sonnet | Integrates the work of several branches or agents in the MackyGames repos |
| `curador-kb` | sonnet | Curates the MackyGames knowledge base. Turns studies, findings and the agents' KB-PENDIENTE blocks into atomic, sourced rules in the right KB, reviews what is stale |

## Product and stores

| Agent | Model | What for |
|---|---|---|
| `app-mac-swift` | sonnet | Expert in native macOS apps in Swift 6 and SwiftUI for MackyGames — macky-store |
| `ux-ui-mac` | sonnet | Expert in UX, UI, content and accessibility of MackyGames' own interface on macOS — macky-store, launchers, "Preparing the game" screens, consent dialogs, menus and translated text |
| `tiendas-y-drm` | opus | Expert in integrating MackyGames games with their stores and protections |

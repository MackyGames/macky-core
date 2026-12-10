# Agentes de MackyGames

Expertos por área. **Fuente única** para Claude Code y Antigravity: cada agente es `agents/<nombre>/SKILL.md` (frontmatter `name`, `description`, `model`).

| Herramienta | Cómo lo ve | Cómo se usa |
|---|---|---|
| Claude Code | `macky-core/.claude/agents` → `agents/` (sesiones en macky-core) y `~/.claude/agents/macky` → `.claude/agents` (sesiones en los juegos) | Subagente: `Agent` con `subagent_type: "<nombre>"`; usa el `model` del archivo |
| Antigravity | `.agents/skills.json` (workspace macky-core) y `~/.gemini/config/skills.json` (todos los workspaces), ambos apuntan a esta carpeta | Skill: el agente la carga por su descripción, o `agent(prompt, type_name="self")` con la skill; Antigravity ignora `model` |

Cada agente termina su respuesta con un bloque `KB-PENDIENTE:`; el hook `tools/hooks/kb_pendientes.py` lo junta para `curador-kb`.

**Agregar o cambiar un agente:** se edita solo aquí (nunca una copia en `~/.claude`, `~/.gemini` ni otro repo). El cuerpo sigue el molde de los demás: terreno (archivos), qué leer primero (`kb get …`), reglas propias, y las reglas comunes y el formato de retorno al final. Agrega la fila abajo y verifica que el frontmatter sea YAML válido.

## Versiones de DirectX

| Agente | Modelo | Para qué |
|---|---|---|
| `dx-ddraw-d3d7` | sonnet | Experto en DirectDraw y Direct3D 1–7 en macky-core |
| `dx-d3d8` | opus | Experto en Direct3D 8 para macky-core. Hoy D3D8 no existe |
| `dx-d3d9` | opus | Experto en Direct3D 9 sobre Metal 4 en macky-core |
| `dx-d3d10-11` | opus | Experto en Direct3D 10 y 11 para macky-core. Hoy no están implementados; diseño decidido |
| `dx-dxgi-d3d12` | opus | Experto en DXGI y Direct3D 12 en macky-core |

## CPU y Windows

| Agente | Modelo | Para qué |
|---|---|---|
| `cpu-x86` | opus | Experto en la traducción de CPU x86 de 32 bits de macky-core |
| `cpu-x64` | opus | Experto en el ejecutor x64 |
| `win32-fidelidad` | sonnet | Experto en los shims de Win32 de 32 bits de macky-core |
| `re-exe` | opus | Experto en ingeniería inversa del ejecutable original de un juego con Ghidra |

## Rendimiento y cachés

| Agente | Modelo | Para qué |
|---|---|---|
| `prep-y-cache` | sonnet | Experto en la preparación de la primera corrida y las cachés de macky-core |
| `medidor` | sonnet | Mide rendimiento en MackyGames antes y después de un cambio |

## Pruebas y flujo

| Agente | Modelo | Para qué |
|---|---|---|
| `triaje-sintomas` | haiku | Recibe un log, un crash o la descripción de un síntoma de cualquier juego de MackyGames, lo cruza con docs/sintomas.md y la KB, y dice qué es, a qué repo y a qué agente le toca, y qué fila agregar |
| `probador-en-vivo` | haiku | Corre un juego de MackyGames con un guion o una ruta concreta |
| `integrador` | sonnet | Integra el trabajo de varias ramas o agentes en los repos de MackyGames |
| `curador-kb` | sonnet | Cura la base de conocimiento de MackyGames. Convierte estudios, hallazgos y los bloques KB-PENDIENTE de los agentes en reglas atómicas con fuente en la KB correcta, revisa lo vencido |

## Producto y tiendas

| Agente | Modelo | Para qué |
|---|---|---|
| `app-mac-swift` | sonnet | Experto en apps nativas de macOS en Swift 6 y SwiftUI para MackyGames — macky-store |
| `ux-ui-mac` | sonnet | Experto en UX, UI, contenido y accesibilidad de la interfaz propia de MackyGames en macOS — macky-store, lanzadores, pantallas "Preparando el juego", diálogos de consentimiento, menús y textos traducidos |
| `tiendas-y-drm` | opus | Experto en integrar los juegos de MackyGames con sus tiendas y protecciones |

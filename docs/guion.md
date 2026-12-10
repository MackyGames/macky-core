# Guion de pruebas dentro del juego (`macky/guion.hpp`)

Un **guion** es un archivo de texto que el propio juego lee y ejecuta paso a paso, sin manos: espera, hace clic, pulsa teclas, captura el cuadro en PNG y sale. Cada paso deja una línea en el log, así que un agente prueba una ruta del juego en **una sola llamada**:

```bash
tools/macky correr <juego>.app --env MACKY_GUION=/ruta/guion.txt \
  --hasta "MACKY_GUION fin" --fallo "MACKY_GUION .* fallo" --max 300
```

En vez de clic manual + capturas + `pgrep` + `tail`, el chat recibe el resumen de `correr` con las líneas `MACKY_GUION` y la ruta de cada PNG.

- **Apagado por defecto:** sin `MACKY_GUION` no se crea nada (ni hilo, ni pipe, ni copia del log).
- **Referente de mecanismo:** el driver `M64_TEST` de daisy (`referentes/daisy/runtime/m64/m64test.m`, ver [daisy-estudio.md](daisy-estudio.md)): manejar la app desde dentro de su proceso e imprimir una línea por paso. Licencia PolyForm NC: se estudió, no se copió código.
- **Código:** `include/macky/guion.hpp`, `src/guion/guion.cpp` (formato y máquina de pasos), `src/guion/guion_sdl.cpp` (teclas y texto por la cola de SDL), captura única en `X86HybridExecutor::RequestFrameCapture` + puente D3D9. Prueba: `ctest -R guion` (`tests/test_guion.cpp`, relojes y ganchos falsos).

## Formato

Un paso por línea; `#` empieza un comentario; los argumentos se separan por espacios y `"entre comillas"` conserva espacios (`\"` dentro).

| Paso | Qué hace |
|---|---|
| `esperar 5s` / `esperar 500ms` | Espera en el **reloj del juego** (virtual en los juegos macky: determinista, no depende de la velocidad del Mac) |
| `esperar 120 cuadros` | Espera N `Present` que dibujaron algo |
| `esperar_log "texto" [60s]` | Espera una línea de stdout/stderr que contenga el texto, escrita **después** de que empezó el paso |
| `esperar_draws 1000 [60s]` | Espera un cuadro con al menos N draw calls (una escena pesada ya en pantalla) |
| `esperar_estado <nombre> [60s]` | Espera un estado propio del juego (`Hooks::state`) |
| `clic <x> <y>` / `clic_derecho <x> <y>` | Clic en coordenadas **del juego** (cliente del invitado, las del back buffer), no de la ventana del Mac |
| `tecla <nombre>` | Pulsa y suelta una tecla por su nombre de SDL: `Escape`, `Return`, `Space`, `F1`, `A`, `Left`… Con modificadores: `Ctrl+Shift+C`, `Cmd+Q`, `Alt+F4` (prefijos `Ctrl`, `Shift`, `Alt`, `Cmd`; se pulsan antes de la tecla y se sueltan después) |
| `escribir "texto"` | Texto como si se tecleara (UTF-8) |
| `captura <archivo.png> [10s]` | El siguiente cuadro dibujado como PNG. Relativo: bajo `MACKY_GUION_SALIDA` (por defecto `/tmp/macky_guion`) |
| `tope <N>s` | Tope por defecto de los `esperar_*`, de las entradas y de los comandos del juego desde ahí (120 s al empezar) |
| `salir` | Termina el guion (`fin ok`) y le pide al juego que cierre (`Hooks::quit`) |
| `<comando del juego> args…` | `Hooks::commands` |

- Los topes `[N s]` son segundos **de pared**: si el reloj virtual se congela, el paso igual falla.
- Un clic o tecla que el juego todavía no puede recibir (el emulador no arrancó) se reintenta cada vuelta hasta el tope.
- Un fallo detiene el guion y llama `Hooks::quit`: una corrida sin manos siempre termina. Un guion que acaba sin `salir` deja el juego abierto (para mirarlo).

## Líneas del log

```text
MACKY_GUION inicio 9 pasos (/ruta/guion.txt)
MACKY_GUION paso 3 va esperar_draws 1000 120s
MACKY_GUION paso 3 ok 1412 draws en el ultimo cuadro (14.2 s)
MACKY_GUION paso 4 ok /tmp/macky_guion/barrio.png 1552x1008 no negro 97% (0.1 s)
MACKY_GUION paso 5 fallo no aparecio "Lot loaded" en 60 s (60.0 s)
MACKY_GUION fin fallo paso 5            |   MACKY_GUION fin ok 9 pasos en 152.3 s
```

- `va` sale al empezar cada paso: si la corrida se cuelga, la última línea `va` dice dónde.
- `no negro N%` es la fracción de píxeles que no son negros: un 0 % casi siempre es una captura vacía.
- `esperar_log` ignora las líneas que empiezan con `MACKY_GUION` (la línea `va` de su propio paso casaría consigo misma). No pongas la palabra `fallo` en un texto de `esperar_log`: la línea `va` casaría con `--fallo "MACKY_GUION .* fallo"`.
- Un archivo ilegible o mal escrito da `MACKY_GUION fallo <archivo> linea N: <motivo>` + `MACKY_GUION fin fallo paso 0` y cierra el juego.

## La captura

`captura` pide al ejecutor **un** cuadro (`RequestFrameCapture`). El puente D3D9 marca el siguiente `Present` como captura, lee el back buffer de la GPU a la CPU solo en ese cuadro y lo entrega; si el cuadro no dibujó nada, espera al siguiente. Mientras no hay pedido no cuesta nada (es un atómico). Es el back buffer del juego a la resolución que el juego pidió (Sims 2: 1552×1008, aunque la capa de Metal sea de 3104×2016; incluye el margen que el motor no muestra), no el drawable de la ventana: el drawable de `CAMetalLayer` es `framebufferOnly` y leerlo obligaría a cambiar la presentación.

Pendiente: la captura solo existe en el puente D3D9 x86. DirectDraw (`x86_ddraw.cpp`), D3D12/DXGI y el ejecutor x64 no la implementan todavía; un juego por esas rutas devuelve `false` en `request_frame` y el paso falla con un motivo claro.

## Plantilla para otro juego

Lo que un juego nuevo (AoM, NFSU2…) hace para tener guiones. Todo lo genérico ya está en macky-core; el juego solo conecta ganchos en su bucle del host. Referencia completa: `sims2-mac/src/main.cpp` (busca `MACKY_GUION`) y `sims2-mac/guiones/`.

### 1. Ganchos mínimos (`macky::guion::Hooks`)

| Gancho | Obligatorio | Cómo lo hace Sims 2 |
|---|---|---|
| `game_seconds` | Sí (si falta, `esperar Ns` usa el reloj de pared) | `exec->PeekVirtualMicros() / 1e6`, 0 mientras el ejecutor no existe |
| `drawn_frames` | Sí | `exec->PresentCountersNow().drawn_presents` |
| `last_frame_draws` | Recomendado | `exec->PresentCountersNow().last_draws` |
| `click(x, y, boton)` | Sí | `WM_MOUSEMOVE` + `WM_xBUTTONDOWN/UP` con `lParam = y << 16 \| x` por `PostHostWindowEvent` (el mismo `post_click` que `MACKY_AUTOCLICK`); `false` sin ejecutor |
| `key` / `text` | Sí si el juego usa teclado | `macky::guion::SdlKeyHook()` / `SdlTextHook()` envueltos en "hay ejecutor": empujan eventos a la cola de SDL y siguen el mismo camino que el teclado real |
| `request_frame(cb)` | Sí | `exec->RequestFrameCapture(cb)`; `false` sin ejecutor |
| `quit` | Sí | El mismo camino que SIGTERM (`force_quit`: guarda HKCU, `RequestStop`, escribe la cobertura). **No** `WM_CLOSE`: el juego puede abrir su propio "¿salir?" y quedarse esperando |
| `state(nombre)` | Opcional | `juego` (ejecutor corriendo), `dibujando` (primer cuadro con dibujo); `-1` para un nombre desconocido |
| `commands` | Opcional | Ninguno todavía |
| `wall_seconds`, `log` | No (solo pruebas) | Sin tocar |

Regla de los ganchos: **nunca bloquean**. Si todavía no se puede (sin ventana, cargando), devuelven `false`/`0` y el paso reintenta en la siguiente vuelta.

### 2. Pasos exactos

1. `#include "macky/guion.hpp"` en el `main` del juego.
2. Antes del bucle principal del host, arma los `Hooks` de la tabla y crea el runner:
   `std::unique_ptr<macky::guion::Runner> guion = macky::guion::FromEnv(std::move(hooks));`
   (devuelve `nullptr` sin `MACKY_GUION`; ya copia stdout/stderr para `esperar_log`).
3. En **cada vuelta** del bucle principal (hilo de SDL, no el del invitado): `if (guion) guion->Tick();`. No bloquea; varios pasos instantáneos pueden correr en la misma vuelta.
4. Si el juego entra por un puente que no captura (DirectDraw, D3D12, x64), `request_frame` devuelve `false` hasta que ese puente llame `exec->DeliverFrameCapture(w, h, bgra)` en su `Present` cuando `exec->FrameCapturePending()`; copia el patrón de `PresentFrame` en `x86_d3d9_bridge.cpp` (`once_capturing`).
5. Escribe un guion de ejemplo en `<juego>/guiones/` (arranque → pantalla clave → captura → `salir`) con las coordenadas de **su** tamaño de ventana anotadas arriba, y un `guiones/README.md` corto con el comando de `correr`.
6. Si el juego tiene un momento que el log no marca y el tiempo virtual no basta (menú listo, partida cargada), agrega un estado en `Hooks::state` leyendo algo propio del juego (una variable del invitado, un contador del ejecutor) en vez de esperar segundos a ciegas.
7. Verifica: `ctest -R guion` en macky-core, compila y firma la `.app`, y corre el guion de ejemplo con `tools/macky correr … --hasta "MACKY_GUION fin" --fallo "MACKY_GUION .* fallo"`.

### 3. Cómo elegir las esperas

- **Lo más robusto:** `esperar_log` con una línea que el juego o el runtime ya imprimen, o `esperar_estado` con un estado propio.
- **Escenas pesadas:** `esperar_draws N` (un menú dibuja decenas de draws; un mundo, cientos o miles).
- **Tiempo virtual** (`esperar Ns`): determinista entre corridas del mismo Mac, pero frágil si cambian las cargas; úsalo para pantallas sin otra señal.
- `esperar N cuadros` sirve para dejar asentar una escena antes de `captura`.

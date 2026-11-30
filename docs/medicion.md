# Medición de rendimiento

Cómo se aplica [Cómo se mide](../PLAN.md#-cómo-se-mide) en la práctica. Hay dos niveles:

1. **`d3d9_bench`**, una prueba sintética de `macky-core`. Sirve para comparar dos commits en minutos, sin juego. Detecta regresiones en `render_core`, en el puente D3D9 y en la migración a Metal 4.
2. **El juego empaquetado contra CrossOver y Sikarugir**, en el mismo Mac. Es lo único que dice si un port está terminado ([regla de rendimiento](../AGENTS.md#regla-de-rendimiento-la-traducción-no-cuesta-de-más)).

Un resultado de `d3d9_bench` nunca reemplaza la medición del juego.

## Condiciones (las dos mediciones)

- Mac conectado a la corriente, sin **Modo de bajo consumo**, con la tapa abierta y pantalla externa igual en las dos corridas.
- Cerrar Xcode, navegadores y todo lo que use GPU. Sin Time Machine ni Spotlight indexando.
- La misma resolución, calidad gráfica y vsync en los tres lados. Se anotan en el registro.
- Cada medida se corre **5 veces** y se reporta la **mediana**. Una corrida sola no vale.

## 1. `d3d9_bench`: antes y después de un cambio

`tools/d3d9_bench.cpp` crea un `IDirect3DDevice9` por el puente guest (un `X86HybridExecutor` con un programa x86 mínimo que llama cada método por la vtable COM, igual que un juego) y dibuja en la GPU Metal real, sin ventana. Cada frame hace `BeginScene`, `Clear`, N draws y `EndScene` + `Present`. Entre draws alterna:

| Cada | Qué cambia |
|---|---|
| draw | `SetVertexShaderConstantF` (4 registros) y `SetPixelShaderConstantF` (1) |
| 4 draws | `SetTexture` (4 texturas de 64×64) |
| 8 draws | `SetStreamSource` (4 vertex buffers) |
| 16 draws | `ALPHABLENDENABLE`, `DESTBLEND`, `ZENABLE` y `MINFILTER` |
| 32 draws | shaders: `vs_2_0` + `ps_2_0` A, `vs_2_0` + `ps_2_0` B o función fija |

Los frames de calentamiento (`--warmup`) compilan shaders y pipelines y no se miden. Con `--warmup 0` el primer frame sale mucho más lento (262 ms contra unos 10 ms de los siguientes, con 500 draws en un M4 Pro): eso es compilación, no draw.

### Banderas

| Bandera | Default | Qué hace |
|---|---|---|
| `--draws N` | 5000 | draws por frame |
| `--frames F` | 3 | frames medidos. Con 100 o más también reporta el p99 |
| `--warmup W` | 1 | frames sin medir al comienzo |
| `--verbose` | apagado | deja el log del puente en la terminal en vez de capturarlo |

Código de salida: `0` bien, `1` falló la corrida, `2` hubo draws fuera de la GPU (los números no sirven), `64` bandera mala.

### Qué reporta

| Campo TSV | Qué es |
|---|---|
| `ms_per_frame`, `fps` | tiempo de pared por frame en el hilo del juego y su equivalente en FPS |
| `max_frame_ms` | el frame más lento de los medidos |
| `us_per_draw` | tiempo total de los frames dividido por los draws: el costo real de un draw con sus cambios de estado |
| `us_draw_call` | solo la llamada `DrawPrimitive`, desde que el guest la hace hasta que vuelve |
| `thread_cpu_ms_per_frame` | CPU del hilo del juego por frame (`CLOCK_THREAD_CPUTIME_ID`) |
| `cpu_ms_per_frame` | CPU de todo el proceso por frame, usuario + sistema (`getrusage`). Incluye los hilos del driver de Metal |
| `rss_mb` | RSS pico del proceso (`ru_maxrss`) |
| `footprint_mb` | `phys_footprint` al final: lo que Monitor de Actividad llama "Memoria" |
| `gpu` | `1` si el log del puente dice `renderer: Metal GPU` y los `Present` registrados tienen `cpu=0 fallbacks=0` |

La tabla por categoría (`DrawPrimitive`, `Set*ShaderConstantF`, `SetTexture`…) muestra cuánto cuesta cada tipo de llamada. El costo de un `Set*` trivial es casi todo el viaje guest → host → guest, así que sirve de piso para saber cuánto agrega el trabajo real de cada método.

Lo que no mide: el tiempo de GPU (Metal ejecuta en paralelo y `Present` no espera a que termine) ni la presentación en pantalla. Para eso está Metal System Trace (sección 2).

### Procedimiento

`d3d9_bench` es un ejecutable de CMake enlazado contra `macky_core`. Queda en `build/d3d9_bench`.

```sh
# 1. Línea base, en el commit de antes
cmake --build build --target d3d9_bench
for i in 1 2 3 4 5; do build/d3d9_bench | grep '^BENCH'; done > /tmp/bench-antes.tsv

# 2. Aplicar el cambio (o cambiar de commit), recompilar y repetir
cmake --build build --target d3d9_bench
for i in 1 2 3 4 5; do build/d3d9_bench | grep '^BENCH'; done > /tmp/bench-despues.tsv

# 3. Mediana de cada campo (cambiar us_per_draw por el que interese)
med() { grep -o "$2=[0-9.]*" "$1" | cut -d= -f2 | sort -n | sed -n 3p; }
for f in us_per_draw us_draw_call thread_cpu_ms_per_frame rss_mb; do
  echo "$f  antes=$(med /tmp/bench-antes.tsv $f)  despues=$(med /tmp/bench-despues.tsv $f)"
done
```

Para comparar dos commits sin tocar el árbol de trabajo, usa un `git worktree` con su propio `build/`.

Criterio propuesto (no viene de `PLAN.md`, ajustar con datos): una diferencia menor que 3 % en la mediana es ruido. Si `us_per_draw` o `thread_cpu_ms_per_frame` suben 3 % o más, es una regresión y se explica en el commit antes de seguir.

Antes de dar un cambio por bueno corre también una carga de juego, con muchos frames cortos:

```sh
build/d3d9_bench --draws 1500 --frames 300 --warmup 2
```

**Migración a Metal 4** ([docs/dxmt-metal4-estudio.md](dxmt-metal4-estudio.md)): desde el paso 6 existe `MACKY_GPU_LEGACY=1`, que vuelve al camino Metal 3. Con eso, el antes y el después se miden con el mismo binario:

```sh
MACKY_GPU_LEGACY=1 build/d3d9_bench | grep '^BENCH'   # Metal 3
build/d3d9_bench | grep '^BENCH'                      # Metal 4
```

`d3d9_bench` mide tiempo, no imagen. La red de seguridad visual de cada paso son las imágenes de referencia de `test_d3d9_bridge` (paso 0 del estudio).

## 2. El juego contra CrossOver y Sikarugir

Se mide la misma escena en los tres: el `.app` de MackyGames, el juego en CrossOver y el juego en Sikarugir. La escena tiene que poder repetirse: una partida guardada fija, la misma cámara y 60 segundos sin tocar nada. Cuando se pueda, también Windows con hardware parecido, como referencia.

En CrossOver y Sikarugir se mide **cada backend gráfico por separado** (DXVK y D3DMetal). Cada uno cuenta como una fila del registro.

### Encontrar el proceso

```sh
pgrep -fl "Sims2EP9"          # el .exe dentro de Wine (CrossOver / Sikarugir)
pgrep -fl "Sims 2"            # el binario del .app de MackyGames
```

Con Wine el proceso puede llamarse `wine64-preloader` o como el `.exe`. Usa siempre el PID, no el nombre.

### Metal System Trace: FPS, 1 % bajo y tirones

```sh
xcrun xctrace record --template 'Metal System Trace' --attach <PID> \
  --time-limit 60s --output ~/Desktop/<juego>-<capa>-mst.trace
```

- **FPS promedio**: presentaciones por segundo del proceso. En Instruments, la pista *Display* del proceso. En la exportación, las tablas `ca-client-present-request` y `displayed-surfaces-per-second`.
- **1 % bajo**: ordena los tiempos entre presentaciones consecutivas. Con el percentil 99 (p99), 1 % bajo = 1000 / p99 en ms.
- **Tirones**: frames por encima de 2× la mediana y actividad del compilador durante la partida (tabla `graphics-compiler-activity-intervals`). En MackyGames, después de "Preparando shaders", esa tabla tiene que estar vacía: si no, es un bug del manifiesto ([PLAN.md](../PLAN.md#-shaders-todo-se-traduce-al-instalar)).
- **Tiempo de GPU por frame**: tabla `metal-gpu-intervals`.

Para exportar una tabla a XML y procesarla:

```sh
xcrun xctrace export --input <archivo>.trace --toc            # lista las tablas (schema=…)
xcrun xctrace export --input <archivo>.trace \
  --xpath '/trace-toc/run[@number="1"]/data/table[@schema="ca-client-present-request"]' \
  > presentaciones.xml
```

Los nombres de tabla se comprobaron con `xctrace` 27.2 sobre `d3d9_bench`. Como el bench no presenta en una ventana, allí `ca-client-present-request` sale vacía. Revisa la `--toc` de tu versión antes de automatizar. Todavía no hay un script que calcule FPS y 1 % bajo desde el XML: por ahora se leen en Instruments.

### Time Profiler: CPU de traducción por frame

```sh
xcrun xctrace record --template 'Time Profiler' --attach <PID> \
  --time-limit 60s --output ~/Desktop/<juego>-<capa>-tp.trace
```

En Instruments: *Call Tree* con *Invert Call Tree* activado y la columna de biblioteca visible. Suma las muestras de la capa de traducción y divide por los frames de la misma ventana (salen del Metal System Trace):

| Capa | Qué cuenta como traducción |
|---|---|
| MackyGames | `macky_core` (puente D3D9, `MetalBackend`, shims Win32) y el despachador de `x86_recomp`. El código recompilado del juego **no** cuenta |
| CrossOver / Sikarugir | Wine (`ntdll.so`, `wined3d`, `user32`…), DXVK + MoltenVK o D3DMetal, y Rosetta 2 (`oahd`/`libRosettaRuntime`) |

La tabla de la exportación es `time-profile`.

### Memoria residente

Cada segundo durante los mismos 60 s. Se reporta el pico y el promedio:

```sh
while kill -0 <PID> 2>/dev/null; do ps -o rss= -p <PID>; sleep 1; done > rss.txt
sort -n rss.txt | tail -1                                     # pico (KB)
footprint <PID> | tail -3                                     # phys_footprint, igual a Monitor de Actividad
```

En CrossOver y Sikarugir, suma también `wineserver` y los procesos auxiliares de Wine de esa botella. Son parte del costo.

### Energía y temperatura

El instrumento *Power Profiler* de `xctrace` no funciona en macOS (solo iOS y iPadOS). Se usa `powermetrics`:

```sh
sudo powermetrics --samplers cpu_power,gpu_power,thermal -i 1000 -n 60 > energia.txt
grep -E "Combined Power|CPU Power|GPU Power" energia.txt      # mW, una línea por segundo
grep -i "pressure level" energia.txt                          # Nominal / Fair / Serious / Critical
```

Se reporta el promedio de *Combined Power* en mW y el peor nivel térmico. Mide todo el Mac, así que vale solo si nada más está corriendo.

### Arranque hasta el menú

Cronómetro desde el doble clic hasta el menú principal interactivo, 5 veces, mediana. En MackyGames no incluye la primera ejecución con "Preparando shaders": esa se mide aparte y se anota.

## Registro

Una fila por corrida (mediana de 5). Va en el `AGENTS.md` del juego, junto a su presupuesto, o en su `docs/`. Para `d3d9_bench`, en el commit que cambia el rendimiento.

| Fecha | Mac (chip, RAM) | macOS | Capa | Versión | Backend | Escena / resolución | FPS prom. | 1 % bajo | CPU traducción (ms/frame) | RSS pico (MB) | Tirones | Energía (mW) | Arranque (s) | Resultado |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| AAAA-MM-DD | M_ Pro, __ GB | 26.x | MackyGames | commit `abc1234` | Metal | | | | | | | | | |
| | | | CrossOver | 25.x | DXVK | | | | | | | | | |
| | | | CrossOver | 25.x | D3DMetal | | | | | | | | | |
| | | | Sikarugir | x.y | DXVK | | | | | | | | | |
| | | | Sikarugir | x.y | D3DMetal | | | | | | | | | |

**Resultado**: `gana` solo si MackyGames supera a la mejor fila de CrossOver y Sikarugir en FPS promedio, 1 % bajo, CPU, RSS y energía, y tiene cero tirones. Si no, `pierde en <métrica>`, y el port no está terminado.

### Referencia de `d3d9_bench`

| Fecha | Mac | macOS | Commit | Comando | ms/frame | us/draw | us DrawPrimitive | CPU hilo (ms/frame) | RSS pico (MB) | gpu |
|---|---|---|---|---|---|---|---|---|---|---|
| 2026-11-30 | M4 Pro, 24 GB | 27.2 | `533b58d` + cambios locales sin commit | `d3d9_bench` (5000 × 3, warmup 1), corrida única | 77.7 | 15.5 | 8.1 | 77.5 | 41.3 | 1 |

En esa corrida, un `Set*` trivial costó 2.1–3.0 µs: ese es hoy el piso del viaje guest → host.

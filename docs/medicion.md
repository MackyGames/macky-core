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

| `--runs N` | 1 | repite en N procesos nuevos y da mediana, mínimo y máximo de cada campo (tabla y línea `BENCHSTAT`) |
| `--against BIN` | ninguno | con `--runs`: alterna cada corrida con otro binario de `d3d9_bench` y da la diferencia en % |

### Modos que imitan a Sims 2

Cada modo cambia el ciclo de draws. Usa el device del juego (`behavior=0x180`) y buffers MANAGED con uso 0x10. Por defecto mide 60 frames tras 5 de calentamiento. Los tamaños por defecto son supuestos: los logs no dicen cuántos vértices ni bytes usa el juego.

| Modo | Qué repite en cada frame | Campos propios |
|---|---|---|
| `--pv` | 20 veces: paleta de 60 huesos, `ProcessVertices` de 500 vértices con 33 instrucciones, y un draw del resultado. `--pv-vs 11\|20\|30`, `--pv-verts`, `--pv-bones`, `--pv-post` (POSITIONT), `--pv-probe` (la prueba de 1 vértice a 0x400 bytes), `--pv-nodraw` | `us_pv`, `ns_per_vertex` |
| `--lock` | 200 veces: `Lock`, escribir, `Unlock` y draw. `--lock-size`, `--lock-range`, `--lock-flags` (16 READONLY, 4096 NOOVERWRITE, 8192 DISCARD), `--lock-buffers` | `us_lock`, `us_unlock`, `us_draw` (incluye la subida a la GPU) |
| `--tex` | 20 veces: `LockRect` del nivel 0, escribir, `UnlockRect` y draw. `--tex-format`, `--tex-size`, `--tex-levels`, `--tex-count`, `--tex-dirty`, `--tex-update` (`UpdateTexture`) | `us_lock`, `us_unlock`, `us_updatetexture`, `us_draw` (incluye la subida) |
| `--ffp` | 2.000 draws de función fija con dos luces y estados que cambian. `--ffp-stages`, `--ffp-ps11`, `--ffp-projected` | `us_draw` |
| `--rtsync` | 200 draws del modo por defecto y, cada `--sync-every` (50), la espera a la GPU de Sims 2 sin query (`0x6a50c0`): `SetRenderTarget` a uno de 16×16, `Clear`, `LockRect` (comprueba el color), `UnlockRect`. `--sync-draw` dibuja en vez de limpiar (la lectura sí tiene que esperar) | `us_lock` |

En los modos, `--draws` son operaciones y `us_per_draw` es el costo de una operación completa. Las escrituras que haría el juego cuentan en el frame, pero no en `us_lock`.

```sh
build/d3d9_bench --pv --runs 9
build/d3d9_bench --lock --lock-range 4096 --lock-flags 4096 --runs 9
build/d3d9_bench --tex --tex-format a8 --tex-dirty 32 --runs 9
build/d3d9_bench --ffp --runs 9 --against ../otro/build/d3d9_bench   # otro commit
```

Dos mediciones a la vez se estorban. Corre una sola y anota la carga, que sale en la primera línea.

### Interruptores de diagnóstico del puente

| Variable | Qué hace |
|---|---|
| `MACKY_D3D9_STATS=N` | cada N `Present`, una línea por cuadro con llamadas, draws, vértices de `ProcessVertices`, KB de `Lock` y subidas a la GPU; luego los 16 métodos más caros. Los tiempos de `Lock` y `ProcessVertices` son los que pide el caso (a) de la auditoría |
| `MACKY_D3D9_SWVP_CONSTS=256..8192` | `MaxVertexShaderConst` que se anuncia con `SetSoftwareVertexProcessing(TRUE)`. Sin la variable: 256. Solo diagnóstico |

El log de errores (`hr=0x8…`) se corta en 40 por método, no en 40 para todo D3D9. La última línea avisa.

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

Atajo: `tools/macky medir antes="<viejo>/build/d3d9_bench" despues="build/d3d9_bench" --lineas ^BENCH` hace los pasos 1–3 en una llamada, con corridas alternadas y el veredicto ruido/CAMBIO al 3 %.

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

### Bases del lote 1 (2026-12-02)

M4 Pro, Release, mediana (mínimo–máximo) de 9 corridas. Carga entre 5 y 7, con otras sesiones compilando: no es un Mac en reposo. Todas con `gpu=1`. Tiempos en µs salvo que se diga.

| Comando | Operación completa | Detalle |
|---|---|---|
| `--pv` (vs_1_1) | 240,6 (236,2–246,2) | **462,1 ns por vértice** (452,6–472,0) |
| `--pv --pv-vs 20` | 239,0 (237,0–242,1) | 457,9 ns por vértice (453,1–464,2) |
| `--pv --pv-vs 30` | 238,8 (237,2–242,8) | 458,0 ns por vértice (454,7–465,1) |
| `--pv --pv-post` | 242,8 (241,1–245,2) | 451,0 ns por vértice (446,6–454,9) |
| `--pv --pv-nodraw` | 229,2 (226,3–232,3) | 455,3 ns por vértice (449,7–461,4) |
| `--pv --pv-probe` | 3,72 (3,53–3,76) | `us_pv` 2,270 (2,176–2,341) |
| `--lock` | 20,97 (20,73–21,77) | lock 1,315; unlock 1,922; draw 13,05 |
| `--lock --lock-flags 8192` (DISCARD) | 18,74 (18,54–19,03) | lock 0,465; unlock 1,171; draw 12,17 |
| `--lock --lock-range 4096` | 17,19 (16,99–17,59) | lock 0,600; unlock 0,363; draw 12,26 |
| `--lock --lock-range 4096 --lock-flags 4096` | 3,34 (3,05–3,70) | lock 0,470; unlock 0,287; draw 2,02 |
| `--lock --lock-flags 16` (READONLY) | 3,61 (3,58–3,69) | lock 1,207; unlock 0,215; draw 1,66 |
| `--tex` (mezcla) | 62,3 (60,9–64,8) | lock 2,24; unlock 2,80; draw 51,6 |
| `--tex --tex-format a8` | 82,3 (80,2–83,3) | draw 73,3 |
| `--tex --tex-format a4r4g4b4` | 104,9 (102,2–105,6) | draw 94,1 |
| `--tex --tex-format r8g8b8` | 95,0 (93,6–96,7) | draw 81,4 |
| `--tex --tex-format a8r8g8b8` | 76,0 (74,6–76,4) | draw 59,7 |
| `--tex --tex-format dxt3` | 24,6 (23,5–25,2) | draw 16,1 |
| `--tex --tex-dirty 32` | 59,4 (58,5–61,2) | draw 50,7: cambiar una esquina cuesta casi lo mismo que cambiar todo |
| `--tex --tex-update` | 63,6 (62,8–65,3) | `UpdateTexture` 2,88; draw 50,4 |
| `--tex --tex-update --tex-dirty 32` | 63,7 (61,5–64,4) | `UpdateTexture` 2,78; draw 51,6 |
| `--ffp` | 2,224 (2,161–2,281) | draw 1,836 |
| `--ffp --ffp-stages 4` | 3,116 (2,947–3,131) | draw 2,577 |
| `--ffp --ffp-ps11 1` | 1,765 (1,732–1,796) | draw 1,382 |

**Costo del lote 1 en el modo por defecto** (`us_per_draw`, alternado):

| Comparación | 5.000 × 3 | 1.500 × 300 |
|---|---|---|
| Rama contra `main` (75d8fe3), cada uno con su banco, 11 corridas, dos pasadas | +0,98 % y +0,93 % | +1,94 % y +1,07 % |
| Solo el puente, apagado: el mismo banco nuevo en los dos, 21 corridas | +0,21 % | +0,48 % |
| `MACKY_D3D9_STATS` encendido contra `main`, 11 corridas | no medido | +3,30 % |

Todo está por debajo del 3 %. La segunda fila compara solo el puente; la diferencia con la primera apunta al banco, sin más pruebas.

### Los cuatro commits sospechosos (caso (a))

El mismo `d3d9_bench` compilado en cada commit, 9 rondas alternando los binarios y quién va primero. `us_per_draw`, mediana y cambio contra 7c26942:

| Prueba | 7c26942 | fb712c9 | 28bed9a | a6e5bc5 | 4989807 |
|---|---|---|---|---|---|
| `--ffp` | 1,894 (1,856–1,926) | 2,175 (+14,8 %) | 2,145 (+13,3 %) | 2,132 (+12,6 %) | 2,152 (+13,6 %) |
| `--ffp --ffp-stages 1` | 1,690 (1,678–1,718) | 1,947 (+15,2 %) | 1,950 (+15,4 %) | 1,953 (+15,6 %) | 1,953 (+15,6 %) |
| `--ffp --ffp-stages 4` | 2,769 (2,708–2,949) | 2,912 (+5,2 %) | 2,975 (+7,4 %) | 3,003 (+8,5 %) | 3,006 (+8,6 %) |
| `--ffp --ffp-ps11 1` | 1,587 (1,567–1,661) | 1,738 (+9,5 %) | 1,709 (+7,7 %) | 1,719 (+8,3 %) | 1,717 (+8,2 %) |
| `--ffp --ffp-ps11 1 --ffp-projected 1` | 1,599 (1,588–1,657) | 1,748 (+9,3 %) | 1,732 (+8,3 %) | 1,740 (+8,8 %) | 1,751 (+9,5 %) |
| `--ffp` con `MACKY_GPU_LEGACY=1` | 1,907 (1,789–1,924) | 2,066 (+8,3 %) | 2,109 (+10,6 %) | 2,133 (+11,9 %) | 2,116 (+11,0 %) |
| por defecto | 2,267 (2,233–2,352) | 2,343 (+3,4 %) | 2,333 (+2,9 %) | 2,359 (+4,1 %) | 2,349 (+3,6 %) |
| `--lock` | 21,655 (21,168–22,290) | +1,8 % | +2,5 % | +0,2 % | +1,5 % |
| `--tex` | 63,426 (61,125–65,590) | −0,3 % | +0,7 % | 0,0 % | +0,4 % |
| `--pv --pv-post` (ns por vértice) | 457,7 (451,2–461,8) | +1,7 % | −0,8 % | −0,1 % | 0,0 % |
| `--pv --pv-probe --pv-post` (`us_pv`) | 1,155 (1,127–1,204) | −0,3 % | −0,6 % | +0,3 % | −0,8 % |

Carga: 4 a 22 durante las filas de función fija y 10 a 19 en las demás (`por defecto`: 4). La primera pasada de función fija, con carga de 2,5 a 3,5, dio lo mismo en `--ffp`: +14,3 % en fb712c9.

Lo que esto muestra:

- **fb712c9 sube el costo de CPU de un draw de función fija** entre 0,14 y 0,28 µs (5 a 15 %). El rango no se cruza con el de 7c26942 en `--ffp` con 1 o 2 etapas.
- 28bed9a, a6e5bc5 y 4989807 no agregan un costo por encima del ruido en estas pruebas.
- **No explica la caída del juego.** Con 3.400 draws, todos de función fija, 0,28 µs son unos 0,95 ms por cuadro. El banco no mide GPU ni el camino que toma el juego cuando ve 8192.

Otros cambios entre 4989807 y la rama, sin aislar el commit: `us_lock` de `--lock` baja 52 % (2,725 a 1,310) y `us_pv` de `--pv-probe` casi se duplica (1,146 a 2,242).

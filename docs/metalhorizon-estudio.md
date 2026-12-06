# Estudio MetalHorizon: qué sirve a `macky-core`, `xbox-bridge`, `macky-store` y `aomretold-mac`

Estudio de `referentes/MetalHorizon/` (alexandreunitypro/MetalHorizon-FH6-Mac-Launcher, commit `e21b54bee36bc55d797b945e4c18ee5ed2d31842`, 2026-12-06, GPL-3.0). Los hechos de referencia, sin nuestras recomendaciones y con su línea exacta, están curados en [`knowledge/metalhorizon/`](../knowledge/metalhorizon/): `kb search "metalhorizon"` desde esta carpeta. Todo lo que dice el README sobre sí mismo está marcado como "afirmado por el proyecto"; no corrimos nada de su código.

## 0. Resumen

- **Qué es:** un lanzador en Swift (SwiftUI, ~14 000 líneas con pruebas) para **un solo juego**, Forza Horizon 6, en Apple Silicon. Resuelve cuatro cosas: (1) tener el juego (copia de Xbox/Microsoft Store, Game Pass o Steam), con descarga propia del paquete cifrado usando la licencia del usuario; (2) correrlo con un Wine parcheado (arm64 + FEX + vkd3d-proton sobre KosmicKrisp en Metal 4, o x86-64 bajo Rosetta con D3DMetal); (3) esconder los problemas con un Doctor y un Autopilot; (4) recoger diagnóstico del jugador.
- **No es nuestro camino.** Usa Wine, FEX y Rosetta; nosotros no (`../AGENTS.md`, "Regla de rendimiento": nunca JIT pura ni Rosetta 2). Casi todo su motor es de **Highball** (GPL-3.0) y de Ferestre/xodus; el aporte propio es el lanzador, los parches Xbox, el Pacer y la UX.
- **Lo valioso para nosotros no es el motor sino tres cosas:** (a) cómo se verifican licencia y propiedad de un juego de Microsoft con la cuenta real del usuario (insumo para `xbox-bridge`); (b) la **explicación mecánica del tirón** que causa una protección que reescribe su propio código bajo traducción de CPU (insumo para entender el riesgo de nuestra ruta híbrida); (c) el patrón **Doctor + Autopilot + reportes con cola** (insumo para `macky-store` y la caché compartida).
- **Licencia:** GPL-3.0. No se copia código; se estudian mecanismos y se reimplementan (sección 6).
- **Cuidado con sus cifras.** El mismo repo dice "60 fps en M5 Pro" (README) y "30 fps estables frente a 50 con tirones" (comentario de código, medición de Highball en un M4 base). Ninguna comparte método ni compara contra otra herramienta en el mismo Mac; no sirven como referencia para ganarle a CrossOver.

## 1. Xbox / Microsoft Store / Game Pass (destino: `xbox-bridge`)

**Qué hace el proyecto** (hechos en `knowledge/metalhorizon/xbox-store-licence-and-download.md`):

| Tema | Mecanismo |
|---|---|
| Propiedad | La cuenta debe ser dueña del juego; "paquete no encontrado" de Xbox se traduce a `not-owned`. Para add-ons, el servicio consulta las colecciones de la Tienda y las resuelve contra el catálogo (ediciones y paquetes cuentan con lo que contienen). |
| Licencia | `xodus-cli run` pide la licencia **en cada arranque**, no solo al descargar. El servicio (`xodus-service`) responde las preguntas de licencia del juego con un token `licenseToken` firmado con el XSTS del título. |
| Tokens | XSTS **autenticado como título** (dispositivo + título + usuario) con la lista de endpoints (NSAL) del propio juego; con solo token de usuario el servidor del juego dice "no disponible". Ticket de delegación en formato JWE compacto. |
| Descarga | Paquete MSIXVC cifrado por HTTP con reintentos y backoff, espejos de CDN, bitácora de archivos hechos (reanudación), espacio verificado antes, pausa limpia con SIGINT, supervisor que mantiene el Mac despierto, reanuda hasta 5 veces y reinicia tras 10 min sin progreso. |
| Ejecutable | Descifrado solo en memoria; en macOS, sobre un disco RAM privado `nobrowse` que se desmonta al salir. |
| `xgameruntime` | DLL de Wine con tokens, XStore, XUser, XGameSave y guardados en la nube (PlayFab). Identidad de paquete (`GetCurrentPackage*`) y `MicrosoftGame.config`. |
| GameInput | Sobre XInput + SDL + GameController.framework; `IGameInputDispatcher`. |
| Sesión | Código de dispositivo en la página de Microsoft, cuenta en el Llavero de macOS, vigilancia de reloj (>5 min de desfase se avisa), contraseña nunca pasa por la app. |

**Qué es reutilizable para `xbox-bridge`** (reimplementado, no copiado):

1. **El mapa del problema**: qué cosas pide `xgameruntime` en un juego del GDK (tokens, licencia, catálogo, roles, imagen de perfil, guardados) y en qué orden fallan. `xbox-bridge/PLAN.md` ya nombra Xodus y `xgameruntime`; esto añade cuáles preguntas concretas llegan y qué pasa cuando el servicio no responde (el juego recibe lo de siempre, "nunca un error").
2. **Contrato de errores del descargador**: líneas `status <fase>` y `error <tipo>` (no-space, not-owned, signed-out, keychain, network, disk, package, clock). Es un buen contrato para cualquier proceso largo que `macky-store` supervise.
3. **Las 50 verificaciones de robustez** (`docs/XODUS-ROBUSTNESS.md` del referente) como lista de casos de prueba: reloj, token vencido, Llavero denegado, 429/503 con `Retry-After`, disco lleno, corte de red.
4. **Identidad de paquete sin empaquetar**: en un proceso sin paquete, `GetCurrentPackage*` devuelve el error sin tocar `*length`; tocarlo hizo que el runtime del juego creyera que había paquete. Esto es de Win32 puro y aplica a nuestros shims de `kernel32`.

**Qué exige el login real** (regla de `xbox-bridge/PLAN.md`: "El login es real"): todo lo anterior. No hay camino sin cuenta del usuario ni sin licencia vigente. Lo que **no** podemos tomar de la idea es cualquier atajo: no se guardan contraseñas, no se falsifica un token, y el Llavero debe quedar con una sola entrada firmada por nuestra app (en MetalHorizon, una segunda copia firmada aparte hizo que macOS preguntara después de cada inicio).

**Aviso de método:** la **regla principal** del org dice que el comportamiento se revisa contra el ejecutable original. Los hechos de MetalHorizon valen como pista de qué buscar; lo que implementemos para *Age of Mythology: Retold* o cualquier título Microsoft se confirma en su `.exe`/`xgameruntime` real. Y "solo se implementa lo que un juego analizado usa": no armamos el catálogo de Tienda completo porque Forza lo use.

**Pregunta abierta para Esteban:** *Age of Mythology: Retold* hoy va por Steam. ¿Queremos la edición de Microsoft Store/Game Pass como segundo destino? Si sí, `xbox-bridge` Paso 4 pasa de "vigilar" a "diseñar", y MSIXVC más descifrado en disco RAM tendría que ajustarse a nuestro modelo sin Wine (no hay descriptor de archivo que Wine reabra; sería un VFS nuestro, ver 2).

## 2. Tirones, DRM y traducción de CPU (destino: `macky-core`)

**Lo que documenta el proyecto** (`knowledge/metalhorizon/rosetta-drm-hitch-and-performance.md`):

- La protección del juego **reescribe su propio código sin parar**. Bajo Rosetta cada pedazo reescrito se traduce de nuevo, la tabla de traducciones se llena y Rosetta la vacía de golpe mientras todos los hilos esperan: congelamientos de 100 a 300 ms cada 10-18 s.
- Aparte, la protección ejecuta unas 2000 instrucciones que **caen en trampa a propósito** cada ~1 s, que su propio manejador emula; bajo Rosetta cada una cuesta decenas de µs, así que se siente como un tirón corto periódico.
- Los remedios son de Rosetta: el **Pacer** (hilo que fabrica funciones nuevas para que Rosetta vacíe la tabla más seguido y en pausas cortas, con un ciclo de trabajo que se ajusta solo) y el **Trap Boost** (subir la prioridad del hilo del servidor de excepciones de Rosetta). El camino sin Rosetta (FEX conserva las traducciones) no los necesita.
- Sobre el chequeo de integridad: el juego se lee a sí mismo tres veces por un nombre `\??\GlobalRoot\...`; si el sistema no da a cada *handle* **su propia posición de lectura**, la segunda lectura devuelve 0 bytes y el juego se cierra solo. En macOS no hay `/proc`, y ese fue el defecto raíz.

**Qué dice esto para nosotros** (inferencias, no medido por el referente en nuestra arquitectura):

1. **El riesgo no es de Rosetta sino de "código generado o reescrito en ejecución".** Nuestra ruta híbrida (estática con traducción de respaldo guardada en disco, `PLAN.md`) rinde mientras el código es estable. Un juego con protección que se reescribe o que ejecuta trampas obliga al respaldo a traducir una y otra vez, el mismo patrón que el Pacer disimula. Un juego así es mal candidato a port; si aparece, el síntoma es medible (ver punto 3).
2. **Los shims de archivos deben comportarse como Windows en las lecturas de integridad.** Cada `CreateFile`/`NtCreateFile` sobre el mismo archivo debe tener su posición propia, `GetMappedFileName`/`NtQueryVirtualMemory` deben dar un nombre coherente de la imagen, y leer el `.exe` propio (varias veces, con y sin offset) debe dar los mismos bytes. Aplica a `win32_vfs` de `macky-core`. No lo hemos comprobado; es una prueba barata y puramente nuestra.
3. **Contadores de "traducción en caliente".** Para decidir si un título es viable, `macky-core` debería informar cuántas traducciones de respaldo se hacen por segundo en estado estable, y el pico de pausa (p99 y máximo de cuadro). El referente solo cuenta "paradas ≥ 20 ms" en un banco sintético; nosotros queremos el dato dentro del juego real.
4. **Lección sobre cuentas de tirones:** su traza de 25 s (mediana 25 ms, p99 142 ms, 6 congelamientos de 175-300 ms) descartó la compilación de shaders (16,5 ms en total) como causa. Antes de culpar a los shaders, medir. Ya lo cubre `docs/medicion.md`; añadir "cola larga de cuadros" como métrica fija.
5. **Memoria:** su ruta nativa exige 24 GB (según un autor, la huella del juego se midió contra 32 GB) y por debajo cae a Rosetta; en ≤16 GB el Autopilot pone tope de 30 fps. Es un recordatorio de que "Mac de 16 GB" es un perfil que hay que medir en nuestros ports, no un detalle.

## 3. Rendimiento y medición

| Tema | Lo del referente | Para nosotros |
|---|---|---|
| Cómo mide | Metal HUD encendido por defecto (`MTL_HUD_ENABLED=1`), una lectura de 35 min; trazas de Metal System Trace de 25 s con mediana/p99/máximo; bancos propios para el Pacer. | `docs/medicion.md` ya pide comparar contra CrossOver/Sikarugir. Añadir las métricas p99, máximo de cuadro y conteo de congelamientos al formato. |
| Cifras | "60 fps en M5 Pro (48 GB, macOS 27.2.1, 1080p, GPU 90 %)" afirmado por el proyecto; "30 estables vs 50 con tirones" en un M4 base, medición de Highball. | Ninguna sirve de vara: sin Mac igual ni misma escena. No citarlas como hechos nuestros. |
| Generación de cuadros | ScreenCaptureKit captura la ventana, el modelo de interpolación de Apple (VideoToolbox, macOS 26) genera 1-3 cuadros intermedios y se dibujan en una capa que no recibe clics; ~1 cuadro de latencia; pide permiso de grabación de pantalla. | Idea para un **mod apagable** (regla de fidelidad: los mods van aparte y solo con el port terminado y Esteban lo pide). No es prioridad. |
| Tamaños del modelo | Algunos tamaños cargan y otros no, sin regla; el app prueba candidatos antes de mostrar. | Si algún día la usamos, probar en vivo, no suponer. |
| Audio | 7.1/7.1.4 por `AUSpatialMixer`; un parche de terceros baja las caídas de Core Audio acotando cada petición a la mitad del periodo. | Insumo para el shim de `dsound`/`winmm` de `macky-core`: no pedir al HAL más de medio periodo por llamada. |
| Memoria 16 GB | README promete una herramienta de RAM/VRAM "primera del mundo"; no hay código. | Nada que tomar. |

## 4. UX del lanzador y operación (destino: `macky-store`, caché compartida)

| Idea de MetalHorizon | Qué hay hoy en MackyGames | Decisión |
|---|---|---|
| **Un botón que siempre hace el siguiente paso** (motor, cuenta, juego, Jugar). | `macky-store/PLAN.md`: biblioteca, importador, lanzador. | **Tomar el patrón** para el primer arranque y "Preparando el juego". Es UX pura, sin código ajeno. |
| **Doctor:** catálogo de problemas, cada uno con tratamientos ordenados (automático, un clic, solo explicar) y **presupuesto de intentos** por tratamiento para no entrar en bucle. | Caché compartida y exportación de diagnóstico. | **Tomar el modelo** para `macky-store`. Lo más reutilizable: presupuesto de intentos y que nunca toque partidas ni la sesión. |
| **Autopilot:** decide tras cada corrida (relanzar una vez, apartar un motor 3 días tras 2 fallos, apagar una opción que tumbó la corrida) y **lo muestra** en "Arreglado por MetalHorizon". | Nada igual. | Adaptar: no tenemos dos motores, pero sí opciones (`MACKY_GPU_LEGACY`, caché) y fallos de preparación. Transparencia total: cada acción queda escrita. |
| **Detectar el fallo del juego por el log, no por el código de salida** (un juego que cae dentro de Wine sale con 0). | Por revisar en `tools/macky log`. | Tomar: comprobar si nuestras corridas leen señales/hallazgos y no solo el código de salida. |
| **Reportes con cola en disco:** carpeta por reporte, reintento según 429/503/507, descarte a los 30 días, ID UUID idempotente, llave ≥32 caracteres, HTTPS salvo localhost, nada se envía mientras el juego corre. | Cola de reintento en disco y envío al salir (≤ 3 s) en `shared_cache`. | **Ya hacemos lo esencial.** Comparar: idempotencia por UUID en el Worker, descarte a 30 días, y "no enviar mientras corre el juego" (nosotros enviamos al salir, está bien). |
| **Consentimiento en tres estados** (Preguntar, Automático, Nunca) y ID anónimo renovable por el usuario. | Consentimiento una vez (Sí/No) en `cache_compartida.cfg`. | Considerar un tercer estado y "renovar ID"; revisar que nuestra descarga de semillas no dependa del consentimiento (ya no depende). |
| **Redacción única** compartida por exportación, reportes y MCP; además se quita el usuario de macOS de las rutas. | Regla de privacidad del org: nunca IP, rutas ni identificadores. | **Tomar el diseño:** una sola función de redacción, probada, usada por todo lo que sale. Verificar que lo tengamos así. |
| **Actualizador** con `SHA256SUMS`, verificación de bundle, firma y ayudante que **restaura la versión anterior** si la nueva no arranca. | `macky-store` firma con Developer ID (más fuerte que su "ad-hoc"). | Tomar el rollback y el "solo instalar cuando nada corre". Usar Sparkle u otro estándar antes de escribir el nuestro (decisión de Esteban). |
| **Localización:** `.lproj` por idioma, `tr()`, generador que falla si cambian los `%@`/`%lld`. Reclaman 34 idiomas; detalle: diagnóstico y reparaciones siguen en inglés. | `macky/locale.hpp` + `ValidateTables`, `REVIEW.md`. | **Ya es mejor:** el nuestro valida claves y `{n}`, y marca "por revisar". Nada que tomar; lección: no dejar pantallas de diagnóstico sin traducir. |
| **Servidor MCP** (30 herramientas) para que un asistente diagnostique con el usuario; no arranca el juego, no lee secretos, todo redactado. | Nada. | **Baja prioridad, proponer a Esteban.** Útil para soporte, pero abre superficie de privacidad; solo si la redacción única existe primero. |

## 5. Lo que no tomamos

- **Wine, FEX, KosmicKrisp, vkd3d-proton, D3DMetal y el Pacer/Trap Boost:** son la ruta que descartamos. El Pacer solo existe porque hay Rosetta.
- **Falsear la GPU (presentar una NVIDIA RTX 4070) para pasar el chequeo del juego:** es un parche de compatibilidad suyo. En nuestro camino, el juego pregunta a nuestro DXGI y la respuesta debe salir del ejecutable original, no de una convención de tercero.
- **"Preparar" el juego bajo Wine con prefijos, DLL overrides y variables `D3DM_*`:** no existe en un `.app` nativo.
- **Descifrar MSIXVC en un disco RAM:** solo tendría sentido si un día soportamos Store/Game Pass (sección 1, pregunta abierta). Sería nuestro VFS, no su parche de Wine.
- **El código en sí:** ver licencias.

## 6. Licencias

- El repo es **GPL-3.0** porque incluye código GPL-3.0 de Highball y parches a xodus (GPL-3.0). La generación de cuadros adapta MetalDuck (GPL-3.0). Los parches a Wine siguen LGPL-2.1+.
- **No copiamos código de aquí ni de xodus, MetalDuck o Highball.** Nuestro repo no es GPL; mezclar obliga a relicenciar. Lo que sí podemos usar: los **hechos del protocolo** de Microsoft observados (nombres de endpoints, formato de mensajes, orden de llamadas) escritos de nuevo desde cero y confirmados contra el ejecutable del juego, y las ideas de UX y de arquitectura.
- **Lo que redistribuyen y no es suyo:** D3DMetal (Apple; lo baja el usuario tras aceptar la licencia de Apple, sin modificar), el cargador de Wine firmado y notarizado de Highball (con la entitlement de arquitectura cruzada), FEX, GStreamer, KosmicKrisp/Mesa, Vulkan loader, vkd3d-proton y DXVK. Nada de eso sirve a nuestro camino.
- **Marcas:** el proyecto aclara que no está afiliado a Microsoft, Xbox, Valve, Apple, CodeWeavers ni NVIDIA. Es un recordatorio para `macky-store`: sin logos de terceros sin permiso.

## 7. Resumen de decisiones

| # | Qué | Prioridad | Destino | Cómo |
|---|---|---|---|---|
| 1 | Lista de preguntas de `xgameruntime`/XStore/licencia por título y errores del descargador (`status`/`error`) | Alta | `xbox-bridge` | Añadir al PLAN como insumo del Paso 4; confirmar contra el `.exe` de AoM Retold |
| 2 | Prueba de lectura de integridad del propio `.exe` (posición por handle, `GetMappedFileName`, lecturas repetidas) | Alta | `macky-core` (`win32_vfs`) | Prueba nueva en `ctest` (diferencial contra comportamiento de Windows) |
| 3 | Métrica de "traducciones de respaldo en estado estable" y cola larga de cuadros en `tools/macky` | Alta | `macky-core` | Ampliar `docs/medicion.md` y `tools/macky probar` |
| 4 | Doctor + Autopilot (tratamientos con presupuesto de intentos, bitácora visible) | Media | `macky-store` | Diseño propio; sin código ajeno |
| 5 | Un solo botón / siguiente paso en el primer arranque | Media | `macky-store` | Patrón de UX |
| 6 | Redacción única y consentimiento en 3 estados con ID renovable | Media | `macky-core` (`shared_cache`) | Revisar `shared_cache` y añadir si falta |
| 7 | Actualizador con rollback y verificación de SHA256 | Media | `macky-store` | Evaluar Sparkle primero |
| 8 | Detectar el fallo por señales del log, no por código de salida | Media | `macky-core` (`tools/macky log`) | Revisar |
| 9 | Servidor MCP de soporte | Baja | `macky-store` | Proponer a Esteban |
| 10 | Generación de cuadros con interpolación de Apple | Baja | mod aparte | Solo si el port fiel está terminado y Esteban lo pide |
| 11 | Soportar edición Microsoft Store/Game Pass de AoM Retold | Pendiente | `xbox-bridge` + `aomretold-mac` | Pregunta abierta a Esteban |

## 8. En qué se diferencia de nuestro camino

| | MetalHorizon | MackyGames |
|---|---|---|
| CPU | Wine + FEX (ARM64EC) o x86-64 bajo Rosetta | Recompilación estática a ARM64, respaldo híbrido; nunca JIT pura ni Rosetta |
| Gráficos | vkd3d-proton sobre KosmicKrisp (Vulkan→Metal 4) o D3DMetal | DirectX directo a Metal 4 en una sola capa |
| Un juego o varios | Un título (FH6) | Muchos, con `macky-core` común |
| Cuenta | Microsoft vía xodus (Rust, GPL-3.0) | Microsoft vía `xbox-bridge` (login real en `WKWebView`) |
| Fidelidad | Parches de compatibilidad (GPU falsa, trucos de Rosetta) | Todo se verifica contra el ejecutable original |
| Qué distribuye | Motores de terceros, cargador firmado de Highball | Solo metadata (mapas de cobertura, hashes); `.dylib` y shaders se generan en el Mac del usuario |
| Medición | HUD y trazas puntuales | Comparación contra CrossOver/Sikarugir en el mismo Mac (`docs/medicion.md`) |

## 9. Qué no pudimos verificar

- Nada se ejecutó; todo es lectura del repo. No sabemos si compila ni si sus cifras se reproducen.
- La fecha del commit (2026-12-06) y el README prometen cosas futuras (FSR4, frame generation propio el 20/12/26, herramienta de RAM/VRAM); no hay código de eso.
- El análisis `ANALYSE-FH6-STORE-MACOS.md` se escribió en una sesión de nube sin Mac y su propio texto dice que parte de lo que afirma sobre FH6 es inferencia de Ferestre para FH5; la sección 7 de ese archivo trae resultados en el Mac de su autor, sin logs en el repo.
- El número de idiomas: el README dice 34; no contamos cadenas ni revisamos traducciones.
- Que el protocolo de licencias y tienda que usa xodus siga igual: depende de servicios de Microsoft que cambian.
- `PASSATION-IA.md` (1014 líneas, en francés) se leyó solo por secciones: la medición del 22 de octubre y la nota de cierre; el resto de la historia no se revisó.

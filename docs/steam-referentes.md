# Steam: qué aprender de lsteamclient (Proton) y NotProton

Estudio de cómo Proton y NotProton conectan un juego de Windows con el cliente nativo de Steam, para decidir el diseño del conector Steam de `macky-core` (`src/steam_bridge/`) y volverlo un "plugin" para todos los juegos de Steam: `aomretold-mac` (x64, `steam_api64.dll`, 12 imports) y `sims2-mac` (x86 de 32 bits, `steam_api.dll`). Se leyó el código; no se compiló ni ejecutó nada. Aquí se **describen mecanismos**: no se copia código.

Fecha: 2026-11-30. Commits leídos: Proton `e78e123` (rama `proton_11.0`), NotProton `135d9ba` (`main`). Hechos curados en la KB: `.claude/knowledge/steam/lsteamclient.md` y `.claude/knowledge/steam/launch-integration.md`.

## 0. Decisión en una página

1. **Mover la frontera a `steamclient`, no a `steam_api`.** Proton no reemplaza `steam_api64.dll`: deja correr la del juego y reemplaza `steamclient(64).dll`, cuya superficie es pequeña y estable entre juegos (`CreateInterface`, `Steam_BGetCallback`, `Steam_FreeLastCallback`, `Steam_GetAPICallResult`, `Steam_ReleaseThreadLocalMemory`, `Steam_IsKnownInterface`, `Steam_NotifyMissingInterface`). Para nosotros eso significa: el `steam_api*.dll` original de cada juego corre traducido como un módulo más (fidelidad gratis: su `RunCallbacks`, `CCallback`, `RestartAppIfNecessary` y su bombeo de `RunFrame` son los del original), y `macky-core` solo implementa "steamclient" una vez para todos. Lo que hoy reimplementa `steam_bridge.cpp` a partir del desensamblado de AoM (despacho de `CCallback`, `ContextInit`, cursor de despacho) queda como referencia y prueba, no como camino de producción. Yo elegiría esta opción: es la que Valve mantiene con más de 100 versiones del SDK y la que escala a 32 bits.
2. **Generar la capa de interfaces (thunks) desde los headers del SDK, por versión.** Con cualquier frontera hace falta: el juego llama métodos virtuales sobre los punteros que recibe. Hoy `SteamInternal_CreateInterface` y `FindOrCreateUserInterface` devuelven el puntero **nativo arm64** del cliente (`steam_bridge.cpp`, líneas 442–466); el código x64/x86 del juego no puede llamar esa vtable. Proton envuelve cada interfaz en un objeto guest (`w_iface` = vtable de thunks + puntero nativo), generado por `gen_wrapper.py` con libclang para cuatro ABI (`w32`, `w64`, `u32`, `u64`). Nosotros: un generador propio (Python + libclang) que lea los headers del SDK **del usuario o de Valve, sin versionarlos**, y emita tablas de vtables/thunks para `w64` (MS x64) y `w32` (`__thiscall`) contra `a64` (ARM64 de Apple). Solo las versiones que piden nuestros juegos.
3. **Convertir callbacks y resultados por (id, tamaño).** El cliente de Mac empaqueta los structs de callback con `pack(4)` (`VALVE_CALLBACK_PACK_SMALL`), Windows con `pack(8)`. Hoy `DispatchMessage` y `OnCallCompleted` pasan `msg.param` tal cual al guest (`steam_bridge.cpp`, líneas 497–538): cualquier callback con un campo de 64 bits después de uno de 32 bits llega corrido (ej. `MicroTxnAuthorizationResponse_t`: 24 bytes en w64, 16 en u64). Proton guarda una tabla generada `{id, sdkver, w_len, u_len, conversor}` (~110 entradas) y elige la variante por el tamaño que pide el juego. Generar la nuestra igual, y arreglar el 703 (`SteamAPICallCompleted_t.m_cubParam`) que debe traducirse al tamaño Windows.
4. **Bombeo y llamadas de vuelta en el hilo del juego.** Lo que el cliente nativo quiere llamar en código del juego (hook de advertencias, `EnableActionEventCallbacks` de Steam Input, salida de depuración de sockets, respuestas de `ISteamMatchmakingServers`) Proton no lo llama desde el hilo del cliente: lo encola y lo ejecuta en el lado Windows al entrar a `Steam_BGetCallback`. Copiar el mecanismo (cola + vaciado en `BGetCallback`), no el código. Con la frontera en `steamclient`, el `RunFrame` de `ISteamUtils`/`ISteamInput`/`ISteamController` (hoy `PENDIENTE` en `steam_bridge.cpp`, línea 572) lo hace el propio `steam_api` original a través de los thunks.
5. **Arranque sin Steam en medio y sin inventar entorno.** El juego se lanza desde nuestra `.app`, no desde Steam: `SteamAppId` (o `steam_appid.txt`) + cliente de Mac abierto con sesión. Lo que `steam_helper`/`steam-shim` hacen en el registro (`HKCU\Software\Valve\Steam\ActiveProcess\{pid, SteamClientDll, SteamClientDll64}`, `SteamPath`) es lo que el `steam_api.dll` de Windows usa para encontrar el cliente: hay que darlo en nuestro shim de registro, pero **solo** las claves que el `steam_api*.dll` del juego lea (confirmarlo en su desensamblado). SteamStub, overlay y VAC quedan fuera hasta que un juego los pida (AoM no tiene SteamStub).

## 1. Los referentes y sus licencias

| | Proton `lsteamclient/` + `steam_helper/` | NotProton `lsteamclient/` + `steam-shim/` + `ntdll-patch/` |
|---|---|---|
| Repo | `ValveSoftware/Proton` @ `e78e123` | `NotProtonNot/NotProton` @ `135d9ba` |
| Qué es | Wrapper que se hace pasar por `steamclient.dll` dentro de Wine y traduce al `steamclient.so`/`.dylib` nativo | Port a macOS del `lsteamclient` de Proton (descarga Proton en el commit `164e0cc` y pisa 3 archivos) + port de `steam_helper` 9.0 + parche de `ntdll` de CrossOver |
| Licencia | Top: BSD-3 (Valve, `LICENSE.proton`). `lsteamclient/LICENSE`: **Steamworks SDK License** (no es libre; permite usar el SDK solo para desarrollar software que use Steamworks). `steam_helper/steam.c`: **BSD-3** (encabezado) | Proyecto: **GPLv3**. `lsteamclient`: **Steamworks SDK License** (`LICENSE.lsteamclient`). `steam-shim`: **BSD-3** (Valve). `ntdll-patch`, `overlay-shim`, `dylib`: GPLv3 |
| Qué podemos tomar | Ideas y estructura. Nada de los 212 `cppISteam*.cpp`, `winISteam*.c`, `*_generated.*` ni de `steamworks_sdk_*` (derivan de los headers del SDK) | Ideas. Nada de código GPLv3 (contaminaría `macky-core`) ni de `lsteamclient` |

**Licencias en una línea:** se describe el mecanismo y se escribe código propio. Los headers del Steamworks SDK no se versionan en `macky-core`; el generador los lee de una ruta local (SDK que el desarrollador descarga con su cuenta de Steamworks) y lo que se versiona es el generador y, si hace falta, tablas numéricas (índices de vtable, tamaños, offsets), que son hechos de interoperabilidad. Esto último hay que **confirmarlo con Esteban** antes de versionar tablas generadas.

## 2. Arquitectura de lsteamclient

### 2.1 Dos mitades y una frontera "unix call"

- **Lado Windows (PE, `steamclient_main.c`, `win*.c`)**: exporta lo mismo que `steamclient.dll` (`lsteamclient.spec`: `CreateInterface`, `Steam_BGetCallback`, `Steam_FreeLastCallback`, `Steam_GetAPICallResult`, `Steam_ReleaseThreadLocalMemory`, `Steam_IsKnownInterface`, `Steam_NotifyMissingInterface`, los `Breakpad_*` como no-op, y el resto como `stub`, incluidos los `hid_*` y los puntos de entrada de `GameOverlayRenderer`).
- **Lado nativo (`unixlib.cpp`, `cpp*.cpp`)**: `dlopen` del cliente real y llamada C++ con la ABI nativa.
- Cada método cruza con un struct de parámetros (`STEAMCLIENT_CALL(<Iface>_<Ver>_<Metodo>, &params)`) y un número de función. Para Wine-WoW64 (juego de 32 bits en host de 64) hay una segunda familia `wow64_*` con punteros de 32 bits (`ptr32<>`, `W32_PTR`).

En `macky-core` la frontera equivalente es la del ejecutor x86/x64 → función host: no hay `unix call`, pero el patrón "struct de parámetros por método + número" es útil para el recompilador (un solo punto de entrada genérico, fácil de trazar).

### 2.2 Interfaces versionadas

- `CreateInterface(name)` llama al nativo y envuelve el resultado con `create_win_interface(name, u_iface)`: busca un constructor por nombre exacto (`steamclient_generated.c`, tabla `{"SteamUser023", &create_winISteamUser_SteamUser023}`), crea `w_iface {vtable, u_iface}` y lo cachea por (puntero nativo, nombre).
- Los métodos que devuelven interfaces (`ISteamClient::GetISteamUser(…, pchVersion)`) también envuelven el resultado con el nombre de versión que pidió el juego.
- Alias binarios declarados a mano (`VERSION_ALIASES`: `SteamUtils003→004`, `SteamApps001→STEAMAPPS_INTERFACE_VERSION001`, …).
- Si no hay constructor: `ERR` y `NULL`. No inventa una interfaz.
- Casos raros: *Mafia II* exige que el puntero de `SteamClient0xx` caiga dentro de `steamclient.dll`, así que Proton reserva esas interfaces (y algunas vtables) en la sección `.data` del `steamclient.dll` real de 32 bits; las w_iface llevan RTTI de MSVC (`init_rtti`).

### 2.3 Generación de thunks

- `gen.sh` borra lo generado y corre `gen_wrapper.py`.
- `gen_wrapper.py` parsea con **libclang** cada SDK de `steamworks_sdk_099u` … `steamworks_sdk_165` (más de 100) cuatro veces: `w32`/`w64` con `-D_WIN32 -fms-extensions -mms-bitfields`, `u32`/`u64` con `-DGNUC`.
- Compara layouts de cada struct entre ABI; solo genera conversor si difieren. Listas a mano: `EXEMPT_STRUCTS` (equivalentes confirmados, p. ej. `CSteamID`), `MANUAL_STRUCTS`, `MANUAL_WOW64_STRUCTS` (incluye `CallbackMsg_t`), `MANUAL_METHODS` (por versión y lado), `MANUAL_TYPES` (punteros a función), `MANUAL_PARAMS` (`nNativeKeyCode`).
- Emite: `win<Iface>.c` (thunks `__thiscall` + vtables), `cpp<Iface>_<Ver>.cpp` (llamada nativa), `unixlib_generated.*` (tablas de funciones y de callbacks), `steamclient_structs_generated.h` (structs por ABI con `#pragma pack`).
- Rutas: `PATH_CONV_METHODS_UTOW`/`WTOU`/`PATH_CONV_STRUCTS` convierten rutas DOS↔Unix en ~25 métodos (`GetAppInstallDir`, `GetUserDataFolder`, `SetInputActionManifestFilePath`, `ActivateGameOverlayToWebPage`, …).

### 2.4 ABI y empaquetado

- **Structs de callback:** Windows usa `pack(8)`; Linux y macOS `pack(4)` (`steamclientpublic.h`: `VALVE_CALLBACK_PACK_SMALL` cuando `__linux__`/`__APPLE__`). Los campos de 64 bits cambian de offset y tamaño total.
- **Llamadas:** en x86 el juego llama con `__thiscall` (`this` en `ECX`); Proton emula eso con wrappers `DEFINE_THISCALL_WRAPPER`/`vtbl_wrapper_N`. En x64 MS: `this` en `RCX`.
- **Retorno de clases:** los métodos que devuelven `CSteamID`/`CGameID` en MSVC devuelven por puntero oculto (`CSteamID* GetSteamID(w_iface*, CSteamID* _ret)`); el lado nativo lo devuelve por valor. El generador lo modela en la firma del thunk.
- **Memoria de 32 bits:** si un puntero devuelto por el cliente no cabe en 32 bits, `get_unix_buffer` lo copia a memoria baja y lo cachea (`GetPersonaName` y similares).
- **Teclas:** `nNativeKeyCode` de `ISteamHTMLSurface` pasa VK→keysym X11; NotProton lo devuelve sin traducir en macOS (no hay X11).

### 2.5 Callbacks y call results

- `Steam_BGetCallback`: pide el mensaje al nativo, calcula el tamaño Windows con la tabla (`callback_len_utow`), reserva el buffer en el heap Windows y copia convirtiendo (`convert_callback_utow`). `Steam_FreeLastCallback` libera ese buffer y luego el nativo.
- Para `703 SteamAPICallCompleted_t` corrige también `m_cubParam` al tamaño Windows del resultado.
- `Steam_GetAPICallResult`: reserva un buffer nativo del tamaño nativo que corresponde al tamaño Windows pedido (`alloc_callback_wtou`), llama y convierte de vuelta.
- La tabla se elige por `id` y tamaño, porque un mismo `id` tiene layouts distintos según la versión del SDK con que se compiló el juego.
- **Llamadas al código del juego:** las funciones que el cliente nativo invocaría en el juego se encolan (`queue_cdecl_func_callback`, `queue_vtable_callback*`) y `execute_pending_callbacks` las corre en el lado Windows antes y después de cada `BGetCallback`. `Set_SteamAPI_CCheckCallbackRegisteredInProcess` se responde siempre "1" y `Set_SteamAPI_CPostAPIResultInProcess` se ignora (`FIXME`).
- `RunCallbacks` no está en lsteamclient: lo hace el `steam_api.dll` del juego llamando a `Steam_BGetCallback`.

### 2.6 Steam Input y overlay

- `ISteamInput`/`ISteamController` se enrutan como cualquier interfaz generada. Manual solo: rutas de glifos (`GetGlyphForActionOrigin`, `GetGlyphPNG/SVG…`) convertidas a ruta DOS y cacheadas por (origen, tamaño, flags), y `EnableActionEventCallbacks`, cuyo callback va por la cola anterior.
- Overlay en Proton: al llegar `GameOverlayActivated_t` (id `0x14b`) señala el evento `__wine_steamclient_GameOverlayActivated` y suelta Shift/Tab con `keybd_event`; descarta desactivaciones espurias.
- Overlay en NotProton (macOS): Steam pone `gameoverlayrenderer.dylib` en `STEAM_DYLD_INSERT_LIBRARIES`; como el loader de Wine con FEX está endurecido y dyld descarta `DYLD_INSERT_LIBRARIES`, lsteamclient los `dlopen` a mano. Un `overlay-shim` propio avisa al overlay cuándo está activo y puentea Metal 4: el overlay de Valve solo engancha la familia de *present* de Metal 3.

### 2.7 Qué cambia NotProton para macOS

- Busca `steamclient64.dll` y luego `steamclient.dll` (Proton solo el de 32 bits) para la memoria de *Mafia II*.
- `Steam_IsKnownInterface` y `Steam_NotifyMissingInterface` pasan a opcionales (si faltan: "conocida" y no-op). Coincide con lo que `steam_bridge.hpp` ya documenta: el slice arm64 de `steamclient.dylib` no los exporta.
- Ruta del cliente: `STEAM_COMPAT_CLIENT_INSTALL_PATH/steamclient.dylib` (ya en Proton bajo `__APPLE__`).
- `ntdll-patch/detour.c`: cuando Wine carga el `steamclient64.dll` real de Valve (copiado al prefijo), reescribe cada export que también exporte `lsteamclient.dll` con un salto (`movabs rax; jmp rax`) y cambia su `DllMain` por "devuelve 1". Es decir, el `steam_api64.dll` del juego carga el `steamclient64.dll` de siempre y termina en lsteamclient.

## 3. Cómo se conecta el juego al cliente

| Mecanismo | Proton / NotProton | Para `macky-core` |
|---|---|---|
| `SteamAppId` | Lado PE lo lee y lo sincroniza al entorno nativo antes de cargar el cliente (`sync_env_var`); igual `IgnoreChildProcesses` | Ya: `ResolveAppId` (variable y luego `steam_appid.txt` en la carpeta del juego) y `SetEnvIfUnset` |
| `SteamGameId` | Marca "proceso de juego" en `steam_helper`; con él se crean eventos `Steam3Master_SharedMemLock`, `Global\Valve_SteamIPC_Class`, ventana `vguiPopupWindow` "Steam", `SteamPath`, `ValvePlatformMutex` | Solo si el `steam_api` o el `.exe` del juego los consulta (verificar) |
| Ayudantes sin juego | NotProton **borra** `SteamAppId`/`SteamGameId` para procesos auxiliares: si no, `SteamAPI_Init` registra al ayudante como el juego y el arranque real falla con `AppError_16` | Nuestra `.app` no debe exportar `SteamAppId` a subprocesos que no sean el juego (p. ej. `TestWebClient.exe` de AoM) |
| Registro | `ActiveProcess\pid`, `SteamClientDll`, `SteamClientDll64`, `Universe=Public`, `SteamPath`, `InstallPath`, `SteamExe`; idioma (`Software\Valve\Steam\language`) y `Apps\<id>\{Installed, Running, Updating}` desde el cliente | Shim de registro con lo mínimo que lea el `steam_api*.dll` de cada juego |
| `libraryfolders.vdf` | `steam_helper` lo escribe con `STEAM_COMPAT_CLIENT_INSTALL_PATH` + `STEAM_COMPAT_LIBRARY_PATHS` | No hace falta salvo que un juego lo lea |
| `steam.exe` falso | Reenvía `steam://…` al cliente nativo; si es `steam://rungameid/<SteamGameId>` del propio juego, señala `PROTON_STEAM_EXE_RESTART_APP` y relanza | Equivale a nuestro `url_launcher` en `RestartAppIfNecessary`. Con la frontera en `steamclient`, lo decide el `steam_api` original |
| Arranque | Desde Steam (herramienta de compatibilidad). Fuera de Steam no hay soporte | Desde nuestra `.app`. Steam solo tiene que estar abierto con sesión; si no, `Init` falla con mensaje honesto (regla ya en `steam_bridge.hpp`) |
| SteamStub (DRM) | `steam_helper`/`steam-shim` crean los semáforos `STEAM_DIPC_CONSUME` y `SREAM_DIPC_PRODUCE` (con la errata original) y responden al `STEAM_START_ACK_EVENT*` que crea el juego | AoM: sin SteamStub. Sims 2 Legacy: por confirmar en Fase 0. Si aparece, es un hallazgo aparte |
| VAC / BattlEye / EAC | VAC no soportado (modo inseguro). BattlEye/EAC: Proton exporta `PROTON_BATTLEYE_RUNTIME`/`PROTON_EAC_RUNTIME` si el runtime está instalado | Fuera de alcance |

## 4. Diseño recomendado para `macky-core`

### 4.1 Dónde vive

`macky-core/src/steam_bridge/` + `include/macky/steam_bridge/`, como ya decidió `aomretold-mac/docs/analisis.md` §8. El repo `steam-bridge/` queda para documentación de plataforma y, si algún día hace falta, la parte que vive fuera del proceso del juego (lanzador, integración con `macky-store`). Una sola implementación sirve a los dos.

### 4.2 Piezas

| Pieza | Qué hace | A mano o generado |
|---|---|---|
| `client_host` (ya existe en buena parte) | `LoadSteamClient`, `MachOArchitectures`, `ResolveAppId`, ruta por `MACKY_STEAMCLIENT_PATH`/`DefaultSteamClientPath` | A mano (ya está) |
| `steamclient_exports` | Las 7 exportaciones de `steamclient(64).dll` vistas desde el guest, x64 y x86 | A mano |
| `iface_registry` | `nombre de versión → constructor`, cache por (puntero nativo, nombre), alias | A mano + tabla generada |
| `thunks_<Iface>_<Ver>` | vtable guest + thunk por método (MS x64 / `__thiscall`) → llamada nativa arm64; retorno por puntero oculto; rutas | Generado |
| `callback_layouts` | `{id, sdkver, w64_len, w32_len, a64_len, conversor}` | Generado |
| `callback_queue` | Llamadas del cliente al código del juego, vaciadas en `Steam_BGetCallback` | A mano |
| `manual/` | Steam Input (glifos → ruta del VFS, action events), `SetWarningMessageHook`, overlay | A mano, solo lo que use un juego |
| Shim de registro/entorno | Claves `ActiveProcess`, `SteamAppId` limitado al proceso del juego | A mano, por juego en su perfil |

**Generador:** `tools/steam_gen.py` (Python + libclang), lee headers de un SDK local (`MACKY_STEAMWORKS_SDK=/ruta`), recibe la lista de versiones de interfaz que pide cada juego (sale del análisis: cadenas `SteamUser023`, `SteamUtils010`, … en el `steam_api*.dll`/`.exe`) y genera solo esas. No se parte de 100 SDKs: de los que piden nuestros juegos.

### 4.3 Pasos en orden

1. **Inventario por juego.** Del `steam_api64.dll` de AoM y del `steam_api.dll` de Sims 2 Legacy: versión del SDK, todas las cadenas de versión de interfaz que pide (no solo las 3 que usa `Init`), y qué claves de registro/entorno lee para encontrar el cliente. Va al `analisis.md` de cada juego.
2. **Generador mínimo** para las interfaces de AoM (conocidas hoy: `SteamClient021`, `SteamUser023`, `SteamUtils010`, `SteamInput006`, `SteamController008`; más las que salgan del paso 1) en `w64`. Prueba unitaria: los layouts generados coinciden con `static_assert` de tamaño/offset para `w64` y `a64`.
3. **Callbacks con conversión** (tabla generada + 703). Prueba con callbacks reales capturados del cliente arm64 (`GameOverlayActivated_t`, `SteamAPICallCompleted_t`, uno con `uint64` desalineado).
4. **Cambio de frontera:** cargar el `steam_api64.dll` original traducido, interceptar su carga de `steamclient64.dll` y servir `steamclient_exports`. Comparar en vivo contra el camino actual de 12 funciones con AoM (app 1934680): `Init`, SteamID, propiedad, ticket para PlayFab, un call result.
5. **Steam Input** en vivo con un mando (glifos, `RunFrame` vía el `steam_api` original, action events).
6. **x86 de 32 bits:** mismo generador con `w32` (`__thiscall`, retornos por puntero oculto, memoria baja de 4 GB para lo que el cliente devuelva). Prueba con Sims 2 Legacy.
7. Overlay solo si Esteban lo pide: depende de que `gameoverlayrenderer.dylib` vea nuestro *present* (Metal 3 sí, Metal 4 no, según NotProton).

### 4.4 Qué conservar de lo actual

- `steam_bridge.hpp`/`.cpp`: carga del cliente, verificación de slice arm64, `ResolveAppId`, mensajes de error honestos, y la regla "nunca éxito sin cliente real". Se reutilizan en `client_host`.
- La reimplementación de las 12 funciones (despacho, `ContextInit`, `RestartAppIfNecessary`) queda como **plan B** si el `steam_api64.dll` original no puede correr traducido, y como oráculo de pruebas. No se borra sin confirmarlo con Esteban.
- Los dos defectos a corregir en cualquier camino: punteros de interfaz nativos entregados al guest (§0.2) y `param` de callbacks sin convertir (§0.3).

### 4.5 Qué NO copiar

- Nada de `lsteamclient/` de Proton ni de NotProton (Steamworks SDK License; derivado de los headers).
- Nada del código GPLv3 de NotProton (`dylib/`, `ntdll-patch/`, `overlay-shim/`).
- `steam_helper`/`steam-shim` son BSD-3: se podrían tomar con aviso de copyright, pero casi todo es específico de Wine (prefijo, VR, `__wine_unix_spawnvp`); no aporta.
- Los parches por AppID de Proton (`setup_steam_registry` con locales por juego, *Granado Espada*, *Worms*, *Mafia II*): son arreglos de compatibilidad de Wine, no comportamiento original.
- El "reporta siempre 1" de `CCheckCallbackRegisteredInProcess`: es un atajo de Proton; nosotros hacemos lo que haga el `steam_api` del juego.

## 5. Riesgos y qué confirmar contra el original

1. **¿Corre el `steam_api64.dll` original traducido?** Es un módulo x64 normal (sin el cifrado de `.text` del `.exe` de AoM, por confirmar con `rabin2 -S`). Si no corre, plan B: la reimplementación actual.
2. **Cómo encuentra el cliente cada `steam_api*.dll`:** registro (`ActiveProcess\SteamClientDll64`), `SteamPath`, pid de Steam vivo, `steam.exe` en la lista de procesos. Leerlo en su desensamblado antes de dar una sola clave en el shim. No copiar la lista de Proton.
3. **Versiones de interfaz exactas por juego** y si el cliente de Mac actual aún las sirve (`Steam_IsKnownInterface` no existe en arm64: hay que probar `CreateInterface` con cada una).
4. **Índices de vtable MSVC vs Itanium:** coinciden mientras no haya destructores virtuales ni sobrecargas; el generador debe comprobarlo por interfaz, no asumirlo (`steam_bridge.cpp` línea 37 lo asume para `ISteamClient021`).
5. **Retorno de `CSteamID`/`CGameID`** por puntero oculto en MSVC: un thunk mal generado corrompe la pila sin error visible.
6. **Callbacks que el juego espera con tamaño concreto:** el original pide `GetAPICallResult` con el tamaño de su versión del SDK; la conversión debe usar ese tamaño, no el del cliente.
7. **Hilo de los callbacks:** Steam Input `EnableActionEventCallbacks` y los hooks deben ejecutarse en el hilo que llama `RunCallbacks`/`BGetCallback`, no en el del cliente.
8. **`SteamAppId` en subprocesos** (AoM lanza `TestWebClient.exe`): heredarlo puede provocar `AppError_16` según NotProton. Confirmar con AoM.
9. **Sims 2 Legacy:** confirmar SteamStub, versión del SDK de su `steam_api.dll` y si importa `steam_api.dll` o la carga dinámicamente.
10. **Overlay y Metal 4:** según NotProton, el overlay de Valve no ve *presents* de `MTL4CommandQueue`. AoM va sobre Metal 4: sin overlay hasta resolverlo, y es una desviación aceptable solo si Esteban lo aprueba.
11. **Licencia de tablas generadas:** confirmar con Esteban si versionar índices/tamaños derivados del SDK es aceptable, o si se generan en la máquina del desarrollador como los shaders.

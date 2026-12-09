# Estudio: integrar los juegos de MackyGames con el sistema de juegos de macOS

Qué hace falta para que un juego nuestro (`TheSims2.app` y los que vengan) encaje con la app Juegos, Game Center, Modo Juego, los controles y el resto de piezas de macOS 26/27, y qué implica cada una. **Es un estudio para decidir; no cambia código del motor.** Los hechos curados, sin recomendaciones, están en [`knowledge/macos-games/system-integration.md`](../knowledge/macos-games/system-integration.md) (`kb search "game center developer id"`).

Fecha: 2026-12-09. Máquina: macOS 27.3, Xcode 27.2, SDK `MacOSX27.2.sdk`. Ningún juego se abrió para este estudio.

**Marcas:**

- **[doc]** verificado en documentación oficial de Apple (URL y fecha en §9).
- **[SDK]** verificado en los headers de `MacOSX27.2.sdk` o en archivos de Xcode 27.2 de esta máquina (ruta en §9).
- **[código]** verificado en nuestro código (archivo:línea).
- **[inferido]** deducción mía, sin prueba; digo de dónde sale.

La KB no cubre Game Center, Modo Juego ni la app Juegos (`kb search "game center"` y `"game mode"` sin resultados útiles). Sí cubre cómo MetalHorizon lee mandos con GameController (`metalhorizon/xbox-store-licence-and-download#package-identity-gameinput-and-the-gdk-surface`). Antecedente propio: en `sims1-engine-arm/docs/plan-launcher-instalador.md` §5.2.3 Esteban ya decidió "solo Modo Juego, sin GameKit" para The Sims 1.

## 0. Resumen

- **Game Center queda fuera para nosotros:** la tabla oficial de capacidades de macOS lo da solo a apps del Apple Developer Program por la App Store (o perfiles de desarrollo/ad hoc), **no a Developer ID** [doc: F6]; Xcode 27.2 dice lo mismo [SDK]. Sin Game Center no hay logros, tablas, desafíos, actividades ni amigos en la app Juegos. Mapear los logros de EA/Valve, además, publicaría su contenido a nombre de la cuenta de Esteban (§7.4). **No recomiendo hacerlo.**
- **Lo que sí sirve, gratis y sin cuenta:**
  1. **Modo Juego:** `LSSupportsGameMode = true` (macOS 26+) en el `Info.plist`; se activa en pantalla completa y da prioridad de CPU/GPU y Bluetooth al doble de frecuencia para mandos y AirPods [doc: F7, F9]. `GCSupportsGameMode` es de iOS, no del Mac [doc: F8].
  2. **Mandos por GameController.framework:** hoy leemos por SDL2 (que por debajo es SDL3 y ya enlaza GameController) [código]. Leer directo da la personalización de Ajustes > Controles de juego y el botón Home de macOS 27 [SDK].
  3. **Metal Performance HUD** (`MTL_HUD_ENABLED=1`) para medir y para ver si Modo Juego está activo [doc: F10].
- **La app Juegos:** Apple solo documenta la entrada por App Store Connect, pero **un `.app` ad hoc sí aparece**: el 2026-12-09 Esteban vio `TheSims2.app` (firma ad hoc, `LSApplicationCategoryType` de juego) en "Continuar jugando" de la app Juegos (§1.2). Falta saber qué lo decide (categoría o solo haberlo abierto).
- **Para repartir los juegos a otras personas** hace falta la cuenta de desarrollador (USD 99/año), Developer ID y notarización. El punto delicado es que el módulo ARM64 que genera "Preparando el juego" se firma en el Mac del usuario y pide `disable-library-validation` (§6.2, §7.2).
- **Guardado en iCloud:** el modelo actual (`~/Documents/Games`) sigue sirviendo. GameSave (macOS 26) es mejor en conflictos, pero pide cuenta, Developer ID y provisioning profile (§5.4).
- **El mayor riesgo no es técnico:** el `.app` se llama "The Sims 2". Antes de distribuir firmado, cambiar a nombre propio de MackyGames (§7.4).
- **Orden:** §6.5.

## 1. App Juegos (Games.app, macOS 26)

### 1.1 Qué es y qué muestra

- Pestañas: **Inicio, Jugar juntos, Biblioteca y Buscar**; Apple Arcade aparece en Inicio [doc: F1, F2].
- **Biblioteca:** "games they've already installed", filtrable por soporte de mando; la marca de "soporta mando" sale de la capacidad Game Controller en Xcode [doc: F2].
- **Jugar juntos y actividad de amigos** salen de los amigos y grupos de Game Center; "Top Played Games" y "Friends Are Playing" también [doc: F2, F5].
- **Desafíos:** se arman sobre tablas de puntaje (leaderboards) de Game Center [doc: F2]. En el SDK, `GKChallenge` está deprecado en 26.0 y lo reemplaza `GKChallengeDefinition` [SDK: `GKChallenge.h:19-21`, `GKChallengeDefinition.h:17`].
- Ajustes de la app: solo "Combinar actividad de juego" (App Store, Arcade, Game Center) y reinicio del identificador [doc: F27].
- Cada pieza de Game Center integrada le da al sistema más datos para mostrar el juego en más lugares [doc: F5].

### 1.2 Cómo entra un juego que no viene de la App Store

- **Lo documentado es el camino App Store:** el juego aparece si su categoría principal en App Store Connect es Juegos; nombre, subtítulo, categoría y clasificación por edad salen de App Store Connect [doc: F2]. La página para desarrolladores dice que los juegos se muestran "automatically" en la app Juegos, sin hablar de otras distribuciones [doc: F3].
- **Para un juego Developer ID o ad hoc, Apple no dice nada** [no encontrado]. Ninguna página liga `LSApplicationCategoryType` con la Biblioteca [no encontrado].
- Fuentes secundarias se contradicen: la reseña de macOS 26 de MacStories dice que la Biblioteca del Mac lista juegos que no son de la Mac App Store, como los de Steam [secundaria: S1]; un hilo de MacRumors reporta que los de Steam, Epic y GOG no aparecían [secundaria: S2].
- **Hipótesis a probar** [inferido]: si la Biblioteca lista apps locales, lo más probable es que use la categoría del `Info.plist` (`LSApplicationCategoryType`), que `TheSims2.app` ya declara. Se comprueba sin abrir el juego: con `TheSims2.app` en `/Applications`, abrir la app Juegos y mirar la Biblioteca. Esto requiere el sí de Esteban solo para abrir la app Juegos, no el juego.
- **Visto en vivo (2026-12-09, captura de Esteban):** `TheSims2.app`, firmado ad hoc y con categoría de juego en el `Info.plist`, sale en "Continuar jugando" de la app Juegos, junto a juegos de la App Store y de Apple Arcade. Queda por probar sin la categoría para saber si es ella o el solo uso lo que lo mete ahí [verificado en vivo].

### 1.3 Qué hace falta para cada cosa

| Lo que muestra la app Juegos | Qué pide | Para nosotros |
|---|---|---|
| Juego en la Biblioteca | Documentado: registro en App Store Connect. Sin documentar: quizá la categoría del `Info.plist` | Probar (§1.2). Si basta la categoría, ya está |
| Marca de "soporta mando" | Capacidad Game Controller (`GCSupportedGameControllers` en `Info.plist`, macOS 10.9+) [doc: F2, F13] | Barato; es una clave de `Info.plist` [inferido: la capacidad de Xcode escribe esa clave] |
| Actividad, amigos, Jugar juntos | Game Center | No disponible para Developer ID (§2) |
| Desafíos | Game Center + tablas de puntaje | Igual |
| Game Overlay (Command-Esc) | Pantalla completa; funciona con cualquier juego en pantalla completa [doc: F9] | Ya lo tenemos si el usuario pone pantalla completa [inferido] |

## 2. Game Center y GameKit

### 2.1 La respuesta corta: Game Center no está disponible para Developer ID

- **Tabla oficial de capacidades de macOS:** columnas "Apple Developer Program", "Developer ID" y "Apple Developer" (cuenta gratis). La fila **Game Center solo tiene marca en Apple Developer Program**; Developer ID y la cuenta gratis van en blanco [doc: F6].
- **Lo mismo en Xcode 27.2 de esta máquina:** el caché de capacidades del portal da a Game Center los tipos de distribución `AD_HOC`, `DEVELOPMENT` y `STORE` (App Store Connect), **sin `DEVELOPER_ID`**; iCloud sí trae `DEVELOPER_ID` [SDK: `DVTPortalCachedPortalCapabilities.json`, ids `GAME_CENTER` e `ICLOUD`, archivo del 19-oct].
- En la práctica: un juego con Game Center **se distribuye por la Mac App Store**, o se prueba con perfiles de desarrollo/ad hoc en Macs registrados (hasta el cupo de dispositivos de la cuenta) [inferido de F6 y del caché].
- La página del entitlement `com.apple.developer.game-center` solo dice "activa Game Center en Xcode" (macOS 10.8+) y no habla de distribución [doc: F26].

### 2.2 Qué pide, aun por la vía App Store

- **Cuenta pagada:** USD 99/año [doc: F21]; las capacidades marcadas solo para el programa exigen la cuenta pagada [doc: F6].
- **Entitlement + provisioning profile:** los entitlements restringidos los autoriza un perfil embebido en `Contents/embedded.provisionprofile` [doc: F20].
- **Configuración de logros, tablas, desafíos y actividades:** en App Store Connect, por su API, o en un **bundle `.gamekit`** de Xcode 26 que se sincroniza con App Store Connect y permite probar en local con el Game Progress Manager [doc: F5]. Eso implica un registro de app con el mismo bundle id [inferido de F5]. El SDK confirma que logros y tablas son "recursos de App Store Connect" con estado `Released`/`Prerelease` (`GKReleaseState`, macOS 15.4) [SDK: `GKReleaseState.h`].
- **Inicializar GameKit:** autenticar al jugador local (`GKLocalPlayer.local.authenticateHandler`) antes de usar cualquier otra API, o todo falla [doc: F5, documentación de GameKit] [SDK: `GKLocalPlayer.h:48`].
- **Logros:** nombres, descripciones e imágenes localizados por idioma; un logro usado no se puede borrar [doc: F5, F25].

### 2.3 Capa de juego en macOS 26/27 (SDK 27.2)

- **Access point (`GKAccessPoint`):** el botón flotante de Game Center; en macOS abre la Game Overlay [doc: F4]. Puede abrir directo un logro, una tabla o un jugador (macOS 15) y "Jugar juntos" (macOS 26) [SDK: `GKAccessPoint.h:68-83`]. `showHighlights` quedó deprecado en 26 [SDK: `GKAccessPoint.h:46`].
- **Actividades (`GKGameActivity`, macOS 26):** sesiones con inicio, pausa y fin, códigos de grupo (*party codes*) e invitaciones compartibles; registran logros y puntajes de la sesión [SDK: `GKGameActivity.h:21-124`] [doc: F5, F28].
- **Desafíos definidos por el desarrollador (`GKChallengeDefinition`, macOS 26)** sobre una tabla de puntaje [SDK: `GKChallengeDefinition.h:17-45`].
- **Notificaciones de logro:** `GKAchievement.showsCompletionBanner` muestra el aviso del sistema al completar [SDK: `GKAchievement.h:46`]. `GKNotificationBanner` está deprecado desde macOS 14 [SDK: `GKNotificationBanner.h:11`].
- **Lista de amigos:** pide `NSGKFriendListUsageDescription` en `Info.plist` [SDK: `GKLocalPlayer.h:183-212`].

### 2.4 ¿Se pueden mapear los logros del juego original a Game Center?

Técnicamente sí; en la práctica no conviene. Detalle y riesgo legal en §7.4. Resumen:

1. **Requiere salir de Developer ID** hacia la App Store o quedarse en ad hoc (Macs registrados), por §2.1.
2. **Requiere publicar contenido ajeno:** el texto y la imagen de cada logro los sube quien registra la app; si son los de EA o Valve, se publica su contenido a nombre de la cuenta de Esteban. La Guía 5.2/5.2.1 de App Review pide usar solo contenido propio o licenciado y no usar marcas sin permiso [doc: F24].
3. **The Sims 2 no tiene logros en el juego** [inferido: el original es de 2004, anterior a los logros de PC; no lo verifiqué en el exe]. Para AoM Retold los logros viven en Steam, y `steam_bridge` habla con el `steamclient.dylib` real, así que deberían llegar a Steam sin hacer nada [inferido: `steamclient_x86.cpp:184` resuelve `GetISteamUserStats`; no probé un logro].
4. **Abusar de Game Center** está prohibido en la Guía 2.5.3 [doc: F24]; replicar logros de otra plataforma no aparece explícito ahí [no encontrado].

## 3. Modo Juego

### 3.1 Hechos

- **Las dos claves existen en el sistema:** la caché dyld de macOS 27.3 contiene las cadenas `LSSupportsGameMode` y `GCSupportsGameMode` (`/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.01`, `.05`, `.30`) [SDK: sistema local, solo prueba que el sistema las lee].
- **Xcode solo expone `GCSupportsGameMode`** como ajuste de compilación (`INFOPLIST_KEY_GCSupportsGameMode`, "Supports Game Mode", booleano) [SDK: `CoreBuildSystem.xcspec:4729-4733`].
- **`LSSupportsGameMode`** (booleano, macOS 26.0+): `true` deja disponible Modo Juego, `false` lo apaga para juegos que no lo necesitan; sin la clave, Modo Juego "might not turn on" [doc: F7].
- **`GCSupportsGameMode` es de iOS/iPadOS 18.0, deprecada en 18.6, sin entrada para macOS** [doc: F8]. Ponerla en un `.app` de Mac no hace daño, pero no sirve; la clave del Mac es `LSSupportsGameMode`.
- **Cuándo se activa:** al entrar el juego en pantalla completa, y se apaga al salir; pide Apple Silicon y macOS 14+. En macOS 26 se prende o apaga desde el ícono de juego de la barra de menús o con **Command-Esc** (Game Overlay > Ajustes > Modo Juego) [doc: F9]. Apple no dice en esa página que haga falta la categoría de juego; el plan de `sims1-engine-arm` y la práctica común la ponen igual [inferido].
- **El Metal Performance HUD muestra si Modo Juego está activo** [doc: F10]. Es la forma barata de comprobarlo sin instrumentar nada.

### 3.2 Nosotros hoy

- `sims2-mac/resources/Info.plist` ya declara `LSApplicationCategoryType = public.app-category.simulation-games` y **no** declara `LSSupportsGameMode` ni `GCSupportsGameMode` [código].
- `LSMinimumSystemVersion` dice 14.0, pero macky-core exige macOS 26 (Metal 4 es base) [código: `sims2-mac/resources/Info.plist`, `AGENTS.md`]. No bloquea nada de este estudio, pero es una inconsistencia que conviene corregir en el mismo cambio.
- La ventana es de SDL; la pantalla completa es la del botón verde de macOS (un Space propio), que es la que activa Modo Juego [inferido: `sims2-mac/src/main.cpp` no llama `SDL_SetWindowFullscreen`].

### 3.3 Qué gana un juego nuestro

- **Prioridad más alta de CPU y GPU** para el juego [doc: F9]. Para nosotros pesa más de lo normal: el intérprete/recompilador y la compilación de pipelines compiten por CPU con todo lo demás, y "Preparando el juego" ya corre `macky_recomp` con `nice 10` (`AGENTS.md`, sección "Preparando el juego"). Cuánto se gana en cuadros **no está medido**: hay que medirlo con `docs/medicion.md` (mediana de varias corridas, con y sin Modo Juego) antes de decir que mejora algo.
- **Doble frecuencia de muestreo Bluetooth** para mandos y AirPods [doc: F9]: menos latencia en el mando y en el audio de `dsound_coreaudio` cuando el jugador usa audífonos Bluetooth.
- **Costo:** una clave en `Info.plist`. No pide cuenta, firma de Developer ID ni entitlement [doc: F7 no menciona ninguno] [inferido que la firma ad hoc basta: no lo probé].
- **Recomendación:** `LSSupportsGameMode = true` en todos los juegos, `LSMinimumSystemVersion = 26.0`, y verificarlo con el HUD en pantalla completa. Es lo primero que haría.
- **Hecho (2026-12-09, rama `claude/modo-juego-7ffc61`):** `macky_game_info_plist(<app> CATEGORY ...)` escribe las tres claves del `Info.plist` (el juego ya no las repite) y `macky::EnableNativeFullscreen(window)` deja el botón verde y Ctrl+Cmd+F en pantalla completa nativa, con la imagen en su proporción y barras negras; sims2-mac es el primero que lo usa. Verificación en vivo: [`docs/modo-juego.md`](modo-juego.md).

## 4. Controles

### 4.1 Qué hay hoy en macky-core

- **No hay `GameController.framework` directo.** `grep -ri "GameController\|GCController"` solo encuentra `src/x86_recomp/x86_dinput8.cpp` y su header, y ahí es `SDL_GameController` de SDL2 [código].
- **DirectInput 8 (32 bits):** `src/x86_recomp/x86_dinput8.cpp` presenta **todo mando como "Controller (XBOX 360 For Windows)"** con la distribución que Windows le da a DirectInput: X/Y palanca izquierda, Rx/Ry derecha, Z = los dos gatillos en un eje, 10 botones y una cruceta (`x86_dinput8.cpp:17-20`, `:154-162`). Lee el primer mando de SDL2 (`:248-256`) o, si el juego lo pide, un estado que pone el host (`include/macky/dinput8_types.hpp:340-352`, `joystick_connected`). Command se mapea a la tecla Windows y Option a Alt (`:21`, `:1109`) [código].
- **Pendiente marcado en ese archivo:** action mapping (`EnumDevicesBySemantics`, `ConfigureDevices`) y force feedback responden `DIERR_UNSUPPORTED`; `SetEventNotification` guarda el evento pero nunca lo señala (`x86_dinput8.cpp:23-25`) [código].
- **XInput: no existe.** Ningún shim de `xinput1_3.dll` / `xinput1_4.dll` / `xinput9_1_0.dll` en 32 ni 64 bits (las coincidencias de `grep xinput` en `src/` son `D3D12_INPUT_ELEMENT`, no XInput) [código].
- **DInput en 64 bits: no existe.** `x64_shims_user32_windows.cpp` solo tiene `SendInput` para teclado y ratón [código].
- **AoM Retold no necesita ninguno de los dos:** su mando va por **Steam Input** (`SteamInput006`) y no importa `dinput8` ni `xinput` (`aomretold-mac/docs/analisis.md:56`, `:76`) [código].
- **SDL por debajo ya usa GameController.framework:** el SDL2 de Homebrew es `sdl2-compat 2.32.74` sobre `SDL3 3.4.20`, y `libSDL3.dylib` enlaza `GameController.framework`, `IOKit`, `ForceFeedback` y `CoreHaptics` (`otool -L`). SDL3 tiene dos caminos en Mac: su driver HIDAPI (lee el USB/Bluetooth crudo de Xbox, DualSense y Switch Pro) y el driver MFi (GameController.framework), con la pista `SDL_HINT_JOYSTICK_MFI` [SDK de SDL3 local]. **Cuál gana para cada mando no lo verifiqué** [inferido: por la documentación de SDL, HIDAPI suele tener prioridad para los mandos que conoce, y entonces la personalización del sistema no aplicaría].

### 4.2 Qué da GameController.framework (SDK 27.2)

- Perfiles específicos: `GCXboxGamepad` (macOS 11, botón Compartir desde 12), `GCDualSenseGamepad` (macOS 11.3, gatillos adaptativos `GCDualSenseAdaptiveTrigger`), `GCDualShockGamepad`; categorías `GCProductCategoryXboxOne`, `DualSense`, `DualShock4`, `MFi`, `HID` (macOS 13), `ArcadeStick` (macOS 14) [SDK: `GCXboxGamepad.h:15`, `GCDualSenseGamepad.h:19`, `GCProductCategories.h:21-32`].
- **Personalización del sistema:** cuando el usuario cambia el mapeo de botones en Ajustes, GameController publica `GCControllerUserCustomizationsDidChangeNotification` y el juego recibe los botones **ya remapeados** (macOS 13) [SDK: `GCController.h:74-95`]. Solo llega a quien lee por GameController; quien lee HID crudo no la ve [inferido].
- **Botón Home (nuevo en macOS 27):** `GCControllerHomeButtonSettingsManager` deja leer qué hace el sistema con el botón Home del mando (abrir la app actual, otra acción o nada) y pedir una acción dentro de la app [SDK: `GCControllerHomeButtonSettingsManager.h:15-33`, `API_AVAILABLE(macos(27.0))`].
- **Fondo:** desde macOS 11.3 una app no recibe el mando si no está al frente, salvo `GCController.shouldMonitorBackgroundEvents = YES` [SDK: `GCController.h:161-169`].
- Batería, luz, hápticos (`GCDeviceBattery`, `GCDeviceLight`, `GCDeviceHaptics`) y la API nueva `GCController.input` (macOS 14) [SDK].

### 4.3 Mapeo a nuestros shims

| Lo que pide el juego | Fuente en Mac | Qué falta |
|---|---|---|
| DirectInput 8, 32 bits (NFSU2, juegos 2000-2008) | Hoy SDL2 → Xbox 360 virtual | Nada para funcionar. Para la personalización del sistema: leer por GameController (ver recomendación) |
| XInput (juegos 2006+, la mayoría de 64 bits) | No hay shim | Un `xinput1_4` / `1_3` / `9_1_0` mínimo: `XInputGetState`, `XInputSetState` (vibración), `XInputGetCapabilities`, `XInputEnable`. El estado sale de la misma fuente que DInput8. Se hace cuando un juego lo importe (`CheckImportCoverage` lo dice en la línea `[imports]`) |
| Steam Input (AoM Retold) | `steam_bridge` sobre `steamclient.dylib` | Lo resuelve Steam: su capa lee el mando del Mac |
| GameInput (GDK, juegos de Xbox PC recientes) | No hay | Fuera de alcance hoy; MetalHorizon lo sirve desde XInput (`metalhorizon/xbox-store-licence-and-download#package-identity-gameinput-and-the-gdk-surface`) |

**Recomendación:** una sola fuente de mando en macky-core, `macky/gamepad.hpp`, que lea **GameController.framework** (un `.mm` chico) y entregue un estado tipo XInput (`XINPUT_GAMEPAD`: botones, 2 palancas, 2 gatillos separados). DInput8 y el futuro XInput leen de ahí. Por qué GameController y no SDL: es lo único que respeta la personalización de Ajustes > Controles de juego y el botón Home, y no depende de qué driver elija SDL. SDL queda como respaldo si GameController no ve el mando. Costo: cero dinero, ninguna cuenta; GameController no pide entitlement [SDK: sin clave de entitlement en los headers] [inferido para el costo].

## 5. Otras piezas

### 5.1 Metal Performance HUD

- Se enciende con `MTL_HUD_ENABLED=1`; `MTL_HUD_LOG_ENABLED=1` y `MTL_HUD_LOG_SHADER_ENABLED=1` dependen de él; en Xcode, esquema > Diagnostics > Show Graphics Overview [doc: F10]. En macOS tiene menú y panel de configuración (triple clic sobre el HUD) [doc: F14]. `MTL_HUD_INSIGHTS_ENABLED=1` da recomendaciones de rendimiento [doc: F10].
- Muestra si Modo Juego está activo [doc: F10]. La doc dice "your Metal app" sin restricciones; sirve con nuestro backend [inferido]. Ya lo citan `docs/metalhorizon-estudio.md:62` y `docs/nx2apple-estudio.md:237`.
- **Para nosotros:** gratis. Documentarlo en `docs/medicion.md` y, si se quiere, un ítem en la consola de desarrollo que relance con la variable. No pide nada de Apple.

### 5.2 Notificaciones de logros

- Las del sistema son las de Game Center (`showsCompletionBanner`) y quedan atadas a §2. La alternativa sin Game Center es `UNUserNotificationCenter` (notificación local), que es lo que Apple recomienda en lugar de `GKNotificationBanner` [SDK: `GKNotificationBanner.h:11`]. Pide permiso de notificaciones al usuario [inferido].
- **Recomendación:** no hacerlo. Sin logros propios no hay qué notificar, y notificar logros de EA es el mismo problema de §7.4.

### 5.3 Captura y grabación

- **Game Overlay:** Command-Esc en pantalla completa o el ícono de juego de la barra de menús [doc: F9]; según MacStories, también el botón Xbox o PS del mando [secundaria: S1].
- **Botones del mando** se pueden asignar a captura de pantalla o a grabar un clip corto, si el mando lo soporta (Ajustes > Controles de juego) [doc: F12].
- **Grabación general:** Command-Shift-5 [doc: F29, leído en resumen de búsqueda, no la página].
- **Para nosotros:** el sistema lo da gratis a cualquier app con ventana; nuestro trabajo es no estorbar. Riesgo concreto: si el juego captura Command-Esc o Command-Shift-5 como teclas del invitado, el atajo del sistema podría no llegar [inferido: `x86_dinput8.cpp:1109` mapea Command a la tecla Windows y `sims2-mac/src/main.cpp:1250-1262` intercepta Command+A]. Hay que probar que esos dos atajos siguen funcionando en pantalla completa.

### 5.4 Guardado en iCloud

- **Hoy:** `ConfigureGameSaveRoot` pone las partidas en `~/Documents/Games/<Juego>/`, que iCloud Drive sincroniza si el usuario tiene "Escritorio y Documentos" activo, y marca "Mantener descargado" una vez por Mac sin pelear si el usuario lo desmarca; las cachés van a `~/Library/Application Support/MackyGames/<Juego>/`, fuera de iCloud (`include/macky/win32_vfs.hpp:189-209`, `src/win32_shims/win32_vfs.cpp:1659`) [código]. No pide cuenta ni entitlement, pero depende de un ajuste del usuario y no maneja conflictos entre dos Macs.
- **GameSave (macOS 26):** guarda en iCloud Drive con manejo de conflictos y juego sin conexión; si iCloud Drive está apagado guarda en local [doc: F18]. Pide la capacidad iCloud con iCloud Documents y un contenedor [doc: F18]. En el SDK: `GSSyncedDirectory openDirectoryForContainerIdentifier:` arranca la sincronización; `finishSyncing:completionHandler:` muestra en una ventana del juego el progreso y **una pantalla del sistema para elegir versión si hay conflicto**; estados `Ready`, `Offline`, `Local`, `Syncing`, `Conflicted`, `Error`, `Closed` [SDK: `GSSyncedDirectory.h`].
- **¿Funciona con Developer ID?** La tabla de capacidades marca iCloud Documents para Developer ID [doc: F6] y el caché de Xcode da a iCloud el entorno "MAC Direct Distribution" con `CloudDocuments` [SDK]. Que GameSave en concreto funcione así no está escrito [no encontrado; inferido que sí].
- **Encaje con nuestro modelo:** GameSave da una URL propia del contenedor, no `~/Documents`. El cambio sería pasar esa URL a `ConfigureGameSaveRoot` como raíz. Las partidas ya guardadas en `~/Documents/Games` necesitarían una migración de una vez [inferido].
- **Recomendación:** quedarse con `~/Documents/Games` por ahora. GameSave pide cuenta pagada, Developer ID, provisioning profile y una migración; solo vale la pena si aparecen conflictos reales entre Macs.

### 5.5 Atajos de teclado del sistema

- Command-Esc abre la Game Overlay y alterna Modo Juego en macOS 26 [doc: F9]; Command-Control-Esc detiene la grabación [doc: F29, resumen de búsqueda].
- Los atajos que el juego no debe tragarse: Command-Tab, Command-Q, Command-H, Command-Esc, Command-Shift-3/4/5, Control-Command-F (pantalla completa) [inferido: atajos estándar de macOS]. Sims 2 ya trata Command-Q como cierre (`sims2-mac/src/main.cpp:1098`) [código]. Falta una prueba común en macky-core de que el teclado del invitado no consume los atajos del sistema.

### 5.6 Game Porting Toolkit

- **Versión actual: Game Porting Toolkit 4** (WWDC26, sesión 357): skills para agentes, entorno de evaluación para juegos de Windows (Metal 4 completo), Metal Shader Converter, metal-cpp y ejemplos [doc: F15, F16].
- Las skills cubren ventanas, ciclo de pantalla completa, ritmo de cuadros, mandos y MetalFX; macOS 27 trae capas de depuración del HUD [doc: F16].
- **HIG "Designing for games":** diseñar para pantalla completa, aceptar la entrada por defecto de cada plataforma (en Mac, teclado y ratón o trackpad), reconocer mandos emparejados solos e integrar Game Center [doc: F17].
- **Para nosotros:** del toolkit ya usamos Metal Shader Converter; el entorno de evaluación es D3DMetal sobre Wine y queda excluido por regla (`.claude/rules/directx-metal4.md`). Lo que sí sirve es la **lista de encaje con el sistema** de la HIG y de las skills: pantalla completa limpia, ritmo de cuadros, mandos reconocidos solos. Leer las skills de GPTK 4 es un estudio aparte que no hice [no verificado].

## 6. Qué implica para nosotros

### 6.1 Costo y requisitos por pieza

| Pieza | Cuenta de desarrollador (USD 99/año) | Firma | Notarización | Entitlement | Provisioning profile | App Store Connect |
|---|---|---|---|---|---|---|
| Categoría de juego + Modo Juego | No | Ad hoc sirve | No | No | No | No |
| Mandos por GameController | No | Ad hoc sirve | No | No | No | No |
| Abrir sin avisos de Gatekeeper | **Sí** | Developer ID | **Sí** | No (sí hardened runtime) | No | No |
| Guardado en iCloud con GameSave | **Sí** | Developer ID | Sí | `com.apple.developer.icloud-container-identifiers` + `icloud-services` | **Sí** (Developer ID) | No |
| Game Center (logros, tablas, desafíos, actividades) | **Sí** | **Solo App Store o desarrollo/ad hoc**, no Developer ID | — | `com.apple.developer.game-center` | Sí | **Sí** (registro de la app y los logros) |

Fuentes de la tabla: capacidades del portal en Xcode 27.2 (`DVTPortalCachedPortalCapabilities.json`: Game Center con distribución `AD_HOC`, `DEVELOPMENT`, `STORE`; iCloud con `DEVELOPER_ID` y entorno "MAC Direct Distribution") [SDK]; `GSSyncedDirectory.h` (usa el primer contenedor de `com.apple.developer.icloud-container-identifiers`) [SDK]; tabla oficial de capacidades de macOS (Game Center solo en Apple Developer Program; iCloud y hardened runtime también en Developer ID) [doc: F6]; costo USD 99/año [doc: F21]; notarización automática, "not App Review" [doc: F19]; perfiles Developer ID para entitlements restringidos, hardened runtime sin perfil [doc: F20]. Que Modo Juego y GameController funcionen con firma ad hoc es [inferido]: ninguna página pide otra cosa.

### 6.2 Qué va en macky-core (genérico)

- **`macky/gamepad.hpp`** (§4.3): estado de mando común desde GameController, con respaldo SDL. DInput8 lo usa ya; XInput cuando un juego lo importe.
- **CMake `macky_bundle_game(<app> ...)`** o ampliar `macky_bundle_locale`/`macky_bundle_recomp`: escribe en el `Info.plist` las claves comunes (`LSSupportsGameMode`, `GCSupportedGameControllers`, `LSMinimumSystemVersion` 26.0) para que ningún juego las olvide. El juego pone su categoría.
- **Firma y notarización** como script en `tools/` (`tools/firmar_y_notarizar.sh`): firma de adentro hacia afuera (`Contents/Helpers/macky_recomp`, dylibs, app) con hardened runtime y entitlements, `notarytool submit --wait`, `stapler staple`. Credenciales en el llavero, nunca en el repo.
- **Entitlements del motor con hardened runtime:** no hay JIT (`grep MAP_JIT` sin resultados) [código], pero el módulo ARM64 que genera "Preparando el juego" se firma ad hoc en el Mac del usuario y se carga con `dlopen` (`src/prepare/prepare.cpp:173`, `src/x86_recomp/x86_hybrid.cpp:1690`), igual que `steamclient.dylib` de Valve (`src/steam_bridge/steam_bridge.cpp:237`) [código]. Con hardened runtime eso pide `com.apple.security.cs.disable-library-validation`, como ya anotó `docs/nx2apple-estudio.md:204` [inferido de esa nota; no probado con una app notarizada]. **Es lo de más riesgo técnico del estudio** (§7.2).
- **GameSave** (si se elige): un `macky/game_save_sync.hpp` que abra el `GSSyncedDirectory` antes de `ConfigureGameSaveRoot` y le pase su URL como `docs_root`.

### 6.3 Qué va en cada juego (`*-mac`)

- `resources/Info.plist`: su `LSApplicationCategoryType` (Sims 2: `simulation-games`; NFSU2: `racing-games`; Zoo Tycoon 2: `simulation-games`), nombre, ícono.
- `CMakeLists.txt`: una línea para llamar al bundle común y otra para el script de firma.
- `*.entitlements` del juego solo si usa iCloud (su contenedor `iCloud.com.mackygames.<juego>`).
- Si algún día hubiera Game Center: sus logros propios, sus textos y sus imágenes, y el registro en App Store Connect. Nada de eso es genérico.

### 6.4 Qué cambia en `macky-store`

- `macky-store/PLAN.md` lanza cada `.app` con `NSWorkspace.openApplication` (paso 2). Eso conserva la identidad del juego como app propia, que es lo que el sistema usa para la app Juegos, Modo Juego y Game Center [inferido: el antecedente de `sims1-engine-arm` §5.2.3 reporta que Modo Juego no se activó en una ventana abierta desde otro proceso; con `openApplication` el juego es su propio proceso y bundle].
- La tienda en sí **no** debe declararse juego (no es un juego; Modo Juego y la app Juegos la tratarían mal).
- Si se distribuye fuera de la App Store, la tienda también va firmada con Developer ID y notarizada, y cada `.app` que instale debe llegar firmado y notarizado (o estampado con `stapler`) para que Gatekeeper no lo bloquee tras descargarlo.

### 6.5 Orden recomendado (de lo más barato y seguro a lo más caro)

1. **Info.plist completo en todos los juegos** (categoría + `LSSupportsGameMode` + `GCSupportedGameControllers` + `LSMinimumSystemVersion` 26.0), vía una función CMake común. Cero dinero, cero cuentas, se prueba en una tarde con el HUD. Da Modo Juego en pantalla completa y, si la app Juegos lista apps locales de categoría juego, la entrada en su Biblioteca (§1.2, por probar).
2. **Mando por GameController en macky-core** (`macky/gamepad.hpp`) y DInput8 encima. Cero dinero. Da personalización del sistema, Home, DualSense/Switch Pro bien nombrados y vibración más adelante. **Decisión de Esteban (2026-12-09): pendiente hasta trabajar un juego que lo necesite, como Prince of Persia (`pop-trilogy-mac`).**
3. **Documentar Metal Performance HUD** (`MTL_HUD_ENABLED=1`) en `docs/medicion.md` y, si se quiere, un ítem de menú de la consola de desarrollo. Gratis.
4. **Cuenta de desarrollador + Developer ID + notarización.** USD 99/año. Es lo que hace falta para repartir los juegos a otras personas sin el "Abrir de todos modos", y es requisito de todo lo que sigue. Antes: resolver qué entitlements necesita el módulo ARM64 generado localmente (§7.2).
5. **GameSave para partidas en iCloud** solo si el modelo actual (`~/Documents/Games` + "Mantener descargado") da problemas reales. Requiere el paso 4 y un provisioning profile.
6. **Game Center: no, por ahora.** No está disponible para Developer ID (§2) y la ruta App Store no aplica a juegos que requieren los archivos de EA del usuario (§7). Si algún día se hace, solo con logros propios de MackyGames, nunca copiando los del original.

## 7. Licencias y riesgos

### 7.1 Licencias

- **Frameworks de Apple** (GameController, GameKit, GameSave, MetalFX): se enlazan del sistema, no se redistribuyen. Su uso lo rige el acuerdo del Apple Developer Program, que se acepta al pagar la cuenta [inferido].
- **SDL2/SDL3:** zlib; ya lo usamos [inferido: licencia conocida de SDL].
- **Game Porting Toolkit:** D3DMetal es propietario y no redistribuible, y nuestras reglas lo excluyen (`.claude/rules/directx-metal4.md`). Lo único de GPTK que usamos es Metal Shader Converter.
- **Referentes:** ninguno se copió para este estudio.

### 7.2 Riesgos técnicos

- **Notarizar con hardened runtime y un módulo generado en el Mac del usuario.** Notarización revisa lo que va dentro del `.app`; el `.dylib` de "Preparando el juego" nace después, firmado ad hoc, y se carga con `disable-library-validation`. Apple permite ese entitlement en Developer ID, pero un `.dylib` que el usuario o un atacante reemplace en `~/Library/Application Support/MackyGames/<Juego>/` también se cargaría [inferido]. Mitigación ya prevista en `prepare.hpp`: el `.meta` con huella del exe y de la ABI; habría que agregar un hash del propio `.dylib` verificado antes del `dlopen`.
- **Modo Juego es decisión del sistema:** aunque estén las claves, macOS decide en ejecución; con el botón verde se activa, en ventana no [inferido + antecedente `sims1-engine-arm` §5.2.3].
- **La app Juegos y Game Center cambian cada año** (macOS 26 reemplazó los desafíos de GameKit por `GKChallengeDefinition` y deprecó `GKChallenge` [SDK: `GKChallenge.h:19-21`]; macOS 27 agregó `GCControllerHomeButtonSettingsManager`). Lo que no dependa de cuentas (categoría, Modo Juego, GameController) envejece mejor.

### 7.3 Riesgo de que Apple rechace o revoque

- **Developer ID se puede revocar** si se firma malware o se infringe el acuerdo; una revocación invalida todas las apps firmadas con ese certificado [doc: F23, en resumen de búsqueda: revocar un Developer ID impide instalar las apps firmadas con él; solo Apple lo revoca a pedido]. La notarización guarda un rastro por clave de firma y Apple puede revocar tickets de versiones no autorizadas [doc: F19]. Las causales exactas del acuerdo del programa no las leí [no encontrado].
- **Lo que más nos expone no es técnico sino de propiedad intelectual:** distribuir firmado con nuestra identidad un `.app` que se llama "The Sims 2", con ícono y textos de EA, pone ese riesgo a nombre de la cuenta de Esteban. Hoy el bundle se llama literalmente así (`CFBundleName`/`CFBundleDisplayName` = "The Sims 2" en `sims2-mac/resources/Info.plist`) [código].
- **Game Center por la vía App Store**, la única disponible (§2), exige revisión de App Review: una app que solo funciona con archivos de EA que el usuario aporta, con nombre y marca de EA, es candidata clara a rechazo por propiedad intelectual (Guía 5.2) [doc: F24, Guías 5.2 y 5.2.1].

### 7.4 Marcas de EA, Valve y Microsoft

- **Nombres de producto:** usar "The Sims 2" para decir *con qué funciona* ("para The Sims 2", "compatible con") es el uso descriptivo habitual; usarlo **como nombre de nuestra app** es lo que se sale de ese uso [inferido; no es asesoría legal]. Recomendación: que el `.app` se llame con nombre propio de MackyGames y diga el juego en la descripción, antes de distribuir firmado.
- **Logros del original en Game Center (la pregunta clave):**
  - **Técnicamente** sí se podría: el juego llama `ISteamUserStats::SetAchievement` (Steam) o la API de EA, nuestro puente lo intercepta y reporta un `GKAchievement` con el mismo identificador [inferido: `steam_bridge` ya resuelve `GetISteamUserStats` en `src/steam_bridge/steamclient_x86.cpp:184`]. The Sims 2 (2004) no tiene logros propios; los de la Ultimate Collection, si existen, vienen de Origin/EA App, no del juego [inferido, sin verificar].
  - **Pero** exige: app en App Store Connect, entitlement de Game Center (no disponible en Developer ID), provisioning profile, y los textos e imágenes de cada logro subidos por nosotros. Los nombres, descripciones e íconos de los logros de EA/Valve son contenido con derechos de autor y marca de ellos; subirlos a App Store Connect a nombre de la cuenta de Esteban es publicar contenido ajeno [doc: F5 y F25 para quién sube textos e imágenes; F24 para la regla de propiedad intelectual; que sea "publicar contenido ajeno" es inferido, no asesoría legal].
  - **Además confunde al jugador:** los logros quedarían en Game Center separados de los de Steam/EA, sin sincronizar.
  - **Veredicto:** no mapear logros del original. Si algún día se quiere Game Center, que sea con logros propios de MackyGames ("Primera partida en Mac", "Preparación completa") y por una ruta de distribución que lo permita.
- **Valve (Steam):** `steam_bridge` habla con `steamclient.dylib` del usuario; no se redistribuye nada de Valve. Mencionar "Steam" para describir compatibilidad es descriptivo [inferido].
- **Microsoft (Xbox, DirectX, XInput):** son nombres de API y de hardware; usarlos en documentación técnica es descriptivo. El nombre que nuestro DInput8 reporta al juego ("Controller (XBOX 360 For Windows)") es interno, lo ve solo el juego, y existe para compatibilidad [código: `x86_dinput8.cpp:162`].

## 8. Qué quedó sin verificar

| Pregunta | Cómo se resuelve |
|---|---|
| ¿Aparece un `.app` ad hoc o Developer ID en la Biblioteca de la app Juegos? ¿Qué lo decide? | Con `TheSims2.app` en `/Applications`, abrir la app Juegos (pedir el sí a Esteban). Probar con y sin `LSApplicationCategoryType` |
| ¿Modo Juego se activa con firma ad hoc y sin la categoría? | Pantalla completa + HUD. Requiere abrir el juego (sí de Esteban) |
| ¿Cuánto rinde de más con Modo Juego? | `docs/medicion.md`, varias corridas con y sin |
| ¿Qué driver de SDL3 toma cada mando (HIDAPI o MFi)? ¿Respeta la personalización del sistema? | Log de SDL con un mando conectado, o leer `SDL_hidapijoystick.c` de SDL3 3.4.20 |
| ¿Command-Esc y Command-Shift-5 llegan al sistema con el juego en pantalla completa? | Prueba manual en la `.app` |
| ¿Notariza un `.app` nuestro con hardened runtime y `disable-library-validation`, y carga el módulo generado? | Requiere cuenta pagada; primera prueba al tenerla |
| ¿GameSave funciona en una app Developer ID? | La tabla de capacidades lo sugiere; no hay doc. Probar al tener cuenta |
| Causales de revocación del acuerdo del programa | Leer el Apple Developer Program License Agreement vigente |
| ¿The Sims 2 / NFSU2 tienen logros en alguna edición? | Revisar el exe y la edición de EA App; no afecta la recomendación |
| Skills de Game Porting Toolkit 4 | Estudio aparte |
| Requisitos exactos de imagen y texto de logros en App Store Connect | La página no cargó; solo importa si algún día se hace Game Center |

Ninguna de estas pruebas se corrió: no se abrió ningún juego ni la app Juegos.

## 9. Fuentes

Consultadas el 2026-12-09. "Sin fecha" = la página no muestra fecha.

**Apple (oficiales)**

| Id | Fuente | Fecha |
|---|---|---|
| F1 | Apple Newsroom, "Introducing the Apple Games app": https://www.apple.com/newsroom/2025/06/introducing-the-apple-games-app-a-personalized-home-for-games/ | 2025-06-10 |
| F2 | WWDC25 sesión 215 (app Juegos): https://developer.apple.com/videos/play/wwdc2025/215/ | 2025 |
| F3 | Apple Developer, Games: https://developer.apple.com/games/ | sin fecha |
| F4 | HIG, Game Center: https://developer.apple.com/design/human-interface-guidelines/game-center | sin fecha |
| F5 | WWDC25 sesión 214 (GameKit): https://developer.apple.com/videos/play/wwdc2025/214 | 2025 |
| F6 | Supported capabilities (macOS): https://developer.apple.com/help/account/reference/supported-capabilities-macos | sin fecha |
| F7 | `LSSupportsGameMode`: https://developer.apple.com/documentation/bundleresources/information-property-list/lssupportsgamemode | sin fecha |
| F8 | `GCSupportsGameMode`: https://developer.apple.com/documentation/bundleresources/information-property-list/gcsupportsgamemode | sin fecha |
| F9 | Soporte, "Use Game Mode on Mac": https://support.apple.com/en-us/105118 | 2026-09-14 |
| F10 | Monitoring your Metal app's graphics performance: https://developer.apple.com/documentation/xcode/monitoring-your-metal-apps-graphics-performance | sin fecha |
| F11 | Soporte, conectar un mando inalámbrico: https://support.apple.com/en-us/111099 | 2026-09-14 |
| F12 | Guía de Juegos para Mac, mandos: https://support.apple.com/guide/games/devf8cec167c/mac | sin fecha |
| F13 | `GCSupportedGameControllers`: https://developer.apple.com/documentation/bundleresources/information-property-list/gcsupportedgamecontrollers | sin fecha |
| F14 | Customizing Metal Performance HUD: https://developer.apple.com/documentation/xcode/customizing-metal-performance-hud | sin fecha |
| F15 | Game Porting Toolkit: https://developer.apple.com/games/game-porting-toolkit/ | vigente |
| F16 | WWDC26 sesión 357 (Game Porting Toolkit 4): https://developer.apple.com/videos/play/wwdc2026/357/ | 2026 |
| F17 | HIG, Designing for games: https://developer.apple.com/design/human-interface-guidelines/designing-for-games | sin fecha |
| F18 | GameSave: https://developer.apple.com/documentation/gamesave | sin fecha |
| F19 | Notarizing macOS software before distribution: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution | sin fecha |
| F20 | TN3125, Inside code signing: provisioning profiles: https://developer.apple.com/documentation/technotes/tn3125-inside-code-signing-provisioning-profiles | sin fecha |
| F21 | Apple Developer Program: https://developer.apple.com/programs/ | sin fecha |
| F22 | Create Developer ID certificates: https://developer.apple.com/help/account/certificates/create-developer-id-certificates | sin fecha |
| F23 | Revoking privileges: https://developer.apple.com/help/account/reference/revoking-privileges (en parte por resumen de búsqueda) | sin fecha |
| F24 | App Review Guidelines (2.5.3, 5.2, 5.2.1): https://developer.apple.com/app-store/review/guidelines/ | vigente |
| F25 | App Store Connect, Game Center properties: https://developer.apple.com/help/app-store-connect/reference/game-center/game-center-properties | sin fecha |
| F26 | Entitlement `com.apple.developer.game-center`: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.developer.game-center | sin fecha |
| F27 | Guía de Juegos para Mac, ajustes: https://support.apple.com/guide/games/devb95767049/mac | sin fecha |
| F28 | `GKGameActivity`: https://developer.apple.com/documentation/gamekit/gkgameactivity | sin fecha |
| F29 | Soporte, grabar la pantalla del Mac: https://support.apple.com/102618 (solo resumen de búsqueda) | sin fecha |

**Secundarias (no oficiales)**

| Id | Fuente |
|---|---|
| S1 | MacStories, reseña de macOS 26 Tahoe, p. 5: https://www.macstories.net/stories/macos-26-tahoe-the-macstories-review/5 |
| S2 | Foro de MacRumors sobre juegos de Steam en la app Juegos: https://forums.macrumors.com/threads/is-there-any-way-to-force-steam-games-into-the-games-app.2469109 |

**Locales (SDK, Xcode y sistema de esta máquina)**

- `MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/` (`GKAccessPoint.h`, `GKGameActivity.h`, `GKChallenge.h`, `GKChallengeDefinition.h`, `GKAchievement.h`, `GKNotificationBanner.h`, `GKLocalPlayer.h`, `GKReleaseState.h`).
- `MacOSX27.2.sdk/System/Library/Frameworks/GameController.framework/Headers/` (`GCController.h`, `GCXboxGamepad.h`, `GCDualSenseGamepad.h`, `GCProductCategories.h`, `GCControllerHomeButtonSettingsManager.h`).
- `MacOSX27.2.sdk/System/Library/Frameworks/GameSave.framework/Versions/A/Headers/GSSyncedDirectory.h`.
- `Xcode.app/Contents/SharedFrameworks/DVTPortal.framework/Versions/A/Resources/DVTPortalCachedPortalCapabilities.json` (caché del portal, 19-oct-2026).
- `Xcode.app/.../SWBCore.framework/Versions/A/Resources/CoreBuildSystem.xcspec` (líneas 3891-3910 categorías de juego, 4729-4733 `GCSupportsGameMode`).
- Caché dyld de macOS 27.3 (`/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/`), búsqueda de cadenas.
- `/opt/homebrew/Cellar/sdl3/3.4.20`, `sdl2-compat/2.32.74` (`otool -L`, `SDL_hints.h`).

# The Sims 2 en iPad: estudio de viabilidad (spike)

Rama `ios-spike` de macky-core, 2026-12-09. Equipo: Mac M4 Pro, 24 GB, Xcode 27.2 (SDK iOS 27.2), CMake 4.4.5.
No se abrió el simulador ni el juego: todo lo de abajo es compilación, enlazado y lectura de código.

## Veredicto

**Sí se puede, en un iPad con chip A14 o M1 en adelante (cómodo desde 6 GB de RAM) y solo en dispositivo real.** El núcleo completo
(intérprete x86, puente D3D9 → Metal 4, shims de Win32, audio) ya compila y enlaza para iPadOS con los
cambios de esta rama, y el módulo nativo de Sims 2 (`sims2_native.dylib`) se generó para iOS sin tocar
`macky_recomp`. Lo que falta es la app anfitriona (la "shell"), SDL2 para iOS, la entrada táctil y el
flujo para llevar los datos y el módulo al iPad.

**Por dónde empezar:** la fase 1 de abajo, en un iPad real con chip M conectado al Mac. **Basta un Apple
ID gratuito**: NX2Apple firma e instala sus apps de iPhone y iPad con Xcode y un *Personal Team*, y esa
ruta conserva el entitlement de memoria (§5, "Firma e instalación"). El simulador de iOS no sirve para
esto: no trae Metal 4.

**Esfuerzo total estimado:** 3 a 5 semanas de trabajo efectivo hasta "se juega en el iPad", en 4 fases.

## Qué se midió

| Prueba | Resultado |
|---|---|
| Compilar cada uno de los 101 archivos de `macky_core` para iPad (`arm64-apple-ios26.0`, `-fsyntax-only`), sin cambios | 87 compilan; 14 fallan (AppKit, audio HAL de Mac, IOKit, `system()`, cabeceras de red de Mac) |
| Lo mismo para el simulador de iOS | 84 compilan; además fallan `gpu_metal4.mm`, `metal_backend.mm` y `shader_aot.mm`: las cabeceras `MTL4*` del SDK del simulador vienen **vacías** (19 líneas contra 437 en el de dispositivo) |
| `libmacky_core.a` completo para iPad con esta rama (CMake `-DCMAKE_SYSTEM_NAME=iOS`) | Compila en 16 s (16 MB) con sus dos `.metallib` para iOS |
| Enlazar un programa de iOS que usa `X86HybridExecutor`, `LoadLiftedModule` y `DirectSoundCreate` | Solo faltan 14 símbolos `SDL_*` (control, teclado, ratón, `SDL_Metal_*`): todo lo demás resuelve contra frameworks de iOS |
| `macky_recomp` del exe `rld-s2mg` con `CXX="xcrun -sdk iphoneos clang++ -target arm64-apple-ios26.0"` | Módulo de 53 MB, 39.891 entradas nativas, Mach-O `platform IOS, minos 26.0`, en 6,6 min (el módulo y su C++ quedaron fuera del repo; el C++ se borró) |
| Compilación de Mac y `ctest` en esta rama | Compila; 63/63 pruebas en verde |

## 1. Dependencias exclusivas de macOS

Patrón usado en la rama: `#if TARGET_OS_OSX` dentro del mismo archivo, con la rama de Mac sin cambios y
una rama de iOS con el equivalente de UIKit o un no-op explícito. Así no hay archivos duplicados y el
comportamiento en Mac no cambia.

| Archivo | Qué usa en Mac | Equivalente en iOS | Estado en la rama | Costo para dejarlo completo |
|---|---|---|---|---|
| `win32_clipboard.mm` | `NSPasteboard` | `UIPasteboard` (mismo modelo: texto, `changeCount`, tablero privado para pruebas) | **Hecho** | Ninguno. Ojo: iOS muestra el aviso "pegado desde…" al leer |
| `host_dialog.mm` (`MessageBoxA/W`) | `NSAlert` modal | `UIAlertController` presentado en el controlador de la ventana activa; el hilo del juego espera con un semáforo | **Hecho** (bloqueante y no bloqueante). En el hilo principal responde el botón por defecto, porque UIKit no tiene bucle modal anidado | Bajo: probarlo en el iPad |
| `window_layer.mm` | `NSView` de la ventana SDL (Cocoa) | `UIWindow` de SDL (`SDL_SYSWM_UIKIT`), mismo recorrido de vistas | **Hecho** | Ninguno |
| `drawable_source.mm` (visibilidad y vsync) | Oclusión y minimizado de `NSWindow`; `displaySyncEnabled` | Estado de la app (`DidEnterBackground` / `WillEnterForeground`). En iOS no existe `displaySyncEnabled`: siempre presenta con vsync | **Hecho** | Bajo. Importante: **una app en segundo plano no puede tocar la GPU** (iOS la cierra), y esto es lo que lo evita |
| `dsound_coreaudio.cpp` | HAL de CoreAudio (`AudioObjectGetPropertyData`) solo para contar canales | `AVAudioSession`. La salida ya es `AudioQueue`, que existe en iOS | **Hecho** (estéreo fijo) | Bajo: la app fija la categoría `Playback` de `AVAudioSession` y pausa el audio en segundo plano |
| `dev_console_panel.mm` | `NSPanel` flotante + menú Ver | Una hoja (*sheet*) sobre el juego o un gesto de tres dedos | No-op (solo `MainDisplayRefreshHz` con `UIScreen`) | Medio, 1-2 días. No bloquea |
| `locale.mm` | `NSAlert` + `NSPopUpButton`; menú Ayuda | `UIAlertController` con lista o selector de SwiftUI; sin barra de menús | Idiomas del sistema y carpeta del bundle funcionan; el selector devuelve el actual | Bajo, 0,5 días |
| `diag_export.mm` | Menú Ayuda + zip en el Escritorio + Finder | `UIActivityViewController` (compartir el zip) | No-op | Bajo, 0,5 días |
| `shared_cache.mm` | Diálogo de consentimiento y menú | `NSURLSession` sí existe; falta el consentimiento | Semillas por HTTP funcionan; nunca envía nada (sin consentimiento) | Bajo, y hoy el envío está apagado de todas formas |
| `boot_screen.mm` | Ícono del Dock | No aplica (el ícono va en el catálogo de assets) | **Hecho** | Ninguno |
| `appkit_menus.h` | `NSMenu` | No hay barra de menús (en iPadOS 26 sí hay una barra de menús propia, opcional) | Solo `MackyNS` fuera de Mac | Ninguno |
| `dxgi_device.cpp` (D3D10+, no lo usa Sims 2) | `CGDirectDisplay` + IOKit | `UIScreen` | Usa la pantalla sintética 1920×1080 que ya existía | Bajo, solo para juegos DXGI |
| `win32_vfs.cpp` | `system("brctl download …")` para iCloud | No hay subprocesos; `NSFileManager startDownloadingUbiquitousItemAtURL` | Omitido | Ninguno si los guardados viven en el contenedor de la app |
| `x64_shims_iphlpapi.cpp` (juegos de 64 bits) | `SIOCGIFMEDIA`, `net/if_arp.h`, `SCDynamicStore` | No existen en iOS | Fuera del build de iOS (Sims 2 es de 32 bits) | Medio, solo si un juego x64 llega a iPad |
| `prepare.cpp` | `fork` + `execv` de `macky_recomp` | **Imposible en iOS**: no hay subprocesos ni compilador | Compila, pero no puede usarse en el iPad | El módulo se prepara en el Mac (ver §3) |
| SDL2 (`metal_backend.mm`, `window_layer.mm`, `window_size.cpp`, `x86_dinput8.cpp` y casi todo el `main.cpp` de sims2-mac: 106 llamadas) | Homebrew por `pkg-config` | SDL2 sí soporta iOS (`SDL_uikit`): ventana, `SDL_Metal_CreateView`, táctil, teclado, trackpad y controles | CMake acepta solo las cabeceras (`MACKY_IOS_SDL2_INCLUDE_DIR`) | Medio, 1-2 días: compilar SDL2 (o `sdl2-compat` + SDL3) como xcframework para iOS |

**SDL2 en iOS (la decisión de fondo).** Me quedaría con SDL2 en vez de escribir la shell en UIKit puro:
`main.cpp` de sims2-mac ya traduce eventos de SDL a mensajes de Windows, y SDL en iOS trae toques,
teclado físico, trackpad/ratón (puntero de iPadOS) y controles. UIKit puro solo hace falta para lo de
arriba (alertas, portapapeles, ciclo de vida), que ya está en la rama.

## 2. Memoria

- **Espacio de direcciones del invitado:** `GuestMemory` reserva 4 GB (`kSpan = 0x100000000`) con
  `PROT_NONE | MAP_NORESERVE` y confirma páginas a medida que el juego las pide. Reservar no consume RAM,
  pero sí *espacio de direcciones* (los números de memoria que el proceso puede usar, aunque no estén
  respaldados por RAM). iOS limita ese espacio por proceso; los 4 GB del invitado más Metal, el módulo de
  53 MB y SDL no deben depender de la suerte. Por eso se pide **`com.apple.developer.kernel.extended-virtual-addressing`**.
- **RAM real:** en el Mac, Sims 2 usa unos 950 MB a 1,1 GB de RSS jugando. En iOS el límite se aplica a
  `phys_footprint` (la memoria que la app tiene a su cargo, que en iOS **incluye la de la GPU**: texturas,
  buffers, pipelines). En Apple Silicon la memoria es unificada, así que la estimación honesta es RSS +
  texturas del juego: **del orden de 1,5 a 2,5 GB**. Falta medir `phys_footprint` con
  `footprint <PID>` en la próxima corrida de Mac (`docs/medicion.md`), sin abrir el juego solo para eso.
- **Límite del iPad:** depende del modelo y no hay tabla pública; Apple recomienda leer
  `os_proc_available_memory()` en tiempo de ejecución. NX2Apple lo midió en un iPhone de 12 GB
  (`NX2Apple/ENTITLEMENTS.md`): **unos 3,3 GB sin el entitlement y 6-8 GB con
  `com.apple.developer.kernel.increased-memory-limit`**. En un M1 de 8 GB las apps pueden pedir hasta
  unos 6 GB (MacRumors, iPadOS 15). Sims 2, con 1,5-2,5 GB estimados, **cabe incluso sin el
  entitlement**, aunque con poco margen en lotes grandes: se pide igual.
- **Ajuste propio de iOS:** el juego cree tener 2047 MB de memoria de video (`win32_shims`) y llena su
  caché de texturas según eso. En el iPad conviene reportar 1024 MB (los textos de `Graphics Rules.sgr`
  ya tienen esa rama) para que el *footprint* no crezca sin límite. `GlobalMemoryStatus` puede seguir
  en 4095 MB porque es memoria del invitado, no de la GPU.
- **Cuenta gratuita y entitlements:** NX2Apple confirma que **Xcode con un Personal Team conserva
  `increased-memory-limit`**, igual que AltStore Classic 2.2+ e Impactor; Sideloadly no, y SideStore solo
  tras habilitarlo en el App ID con GetMoreRam. Falta probar `extended-virtual-addressing` con
  Personal Team, que NX2Apple no pide (el Switch no necesita 4 GB contiguos): es la primera prueba de la
  fase 1.

## 3. Código nativo: AOT sí, JIT no

- **El intérprete no crea páginas ejecutables:** en `src/x86_recomp` y `src/x64_recomp` no hay
  `PROT_EXEC`, `MAP_JIT` ni `pthread_jit_write_protect`. Las pilas de las fibras son memoria normal de
  lectura y escritura. Esto cumple la regla de iOS: nada de JIT (código de máquina generado mientras la
  app corre).
- **El módulo AOT** (código ARM64 compilado antes de correr, a partir de la cobertura) es una librería
  normal que se carga con `dlopen`. En iOS eso funciona si la librería viene **dentro del `.app`,
  firmada con el mismo equipo**, idealmente como `Frameworks/Sims2Native.framework`. NX2Apple ya validó
  exactamente esto en un iPhone con sideload (`NX2Apple/notes/probe-dlopen.md`, "Result: FEASIBLE",
  2026-10-26).
- **Generarlo para iOS no exige cambiar `macky_recomp`:** ya respeta la variable `CXX`. Con
  `CXX="xcrun -sdk iphoneos clang++ -target arm64-apple-ios26.0"` salió un módulo `platform IOS`
  completo. Falta una bandera `--target ios` que lo deje explícito, lo empaquete como `.framework` y
  ponga el *install name* `@rpath/...`. Observación: con `xcrun` en `CXX` la compilación usó un solo
  núcleo (98 % de CPU con `--jobs 12`): revisarlo antes de que sea el camino normal.
- **Consecuencias para el producto:**
  1. **El iPad no puede preparar el juego:** no hay compilador ni subprocesos. "Preparando el juego"
     pasa al **Mac del usuario**: `macky_recomp` con su propio exe, empaquetar, firmar e instalar en el
     iPad. Es el mismo modelo de NX2Apple: una shell y un framework por juego hecho en el Mac; el
     framework se puede actualizar sin reinstalar la shell (§5, "Firma e instalación").
  2. **Sin módulo no se puede jugar:** el intérprete solo hace unos 80 M pasos/s contra 854 M con el
     módulo (0,8 % interpretado), según `sims2-mac/KANBAN.md`. Es 10 veces más lento.
  3. **El módulo es código derivado del juego:** igual que en Mac, se construye en la máquina del
     usuario con su copia y nunca se reparte. Una build de TestFlight puede llevar la shell, pero no el
     módulo de Sims 2.
- **Shaders:** la traducción D3D9 → MSL compila MSL mientras el juego corre (`newLibraryWithSource`) y
  guarda archives de pipelines. Eso sí está permitido en iOS; no es JIT de CPU. La caché de pipelines
  del Mac **no** sirve en el iPad (otro GPU y otro SDK): se rehace en el primer arranque.

## 4. Metal 4 en iPadOS

- `gpu_metal4.mm`, `metal_backend.mm`, `shader_aot.mm`, `dxgi_metal.mm`, `metal_compile.mm` y
  `ddraw_presenter.mm` compilan para iPad **sin cambios**: el puente D3D9 → Metal no usa API exclusivas
  de Mac (no hay `MTLStorageModeManaged` ni `displaySyncEnabled` en `render_core`; el único
  `displaySyncEnabled` estaba en `drawable_source.mm` y quedó en la rama de Mac).
- **Metal 4 depende del chip, no de la versión de iPadOS.** Exige **A14 / M1 o superior** (WWDC25,
  "Discover Metal 4"): un iPad con un chip anterior puede tener iPadOS 26 instalado y aun así
  `supportsFamily:MTLGPUFamilyMetal4` responde NO. En iPad: iPad Pro 2021+, iPad Air 2020+,
  iPad mini 2021+ e iPad 2022+ (página de soporte de Metal de Apple).
- **Sims 2 no depende de Metal 4.** Su puente D3D9 (`metal_backend.mm`) ya tiene la ruta Metal 3: la
  usa sola cuando falta Metal 4 ("Metal 3 (Metal 4 unavailable)") y es la que se prueba en el Mac con
  `MACKY_GPU_LEGACY=1`. Solo `gpu_metal4.mm` (D3D12/DXGI, otros juegos) exige Metal 4. Abrir el piso a
  iPads anteriores al A14 costaría: (1) bajar el `CMAKE_OSX_DEPLOYMENT_TARGET` y poner `iOS 26.0` en los
  `@available(macOS 26.0, *)` de `metal_backend.mm` y `shader_aot.mm`, porque el `*` da verdadero en
  cualquier iOS; (2) auditar qué pide la ruta Metal 3 a la GPU (sin hacer). Aun así esos iPads tienen
  3-4 GB de RAM, así que la memoria los deja fuera antes que Metal.
- **El piso real es la RAM**, no la GPU. El presupuesto de memoria por app crece con la RAM del equipo
  (NX2Apple midió unos 3,3 GB en un iPhone de 12 GB sin el entitlement), y Sims 2 pide 1,5-2,5 GB:

  | iPad | Chip | RAM | Texturas BC (DXT) | Veredicto |
  |---|---|---|---|---|
  | Air 4 (2020), iPad 10.ª gen (2022) | A14 | 4 GB | Probablemente no | Metal 4 sí; sin BC y con 4 GB, muy justo. Probarlo, no prometerlo |
  | mini 6 (2021) | A15 | 4 GB | Probablemente no | Igual que el anterior |
  | iPad 11.ª gen (2025) | A16 | 6 GB | Probablemente no | Puede andar, con texturas descomprimidas |
  | mini 7 (2024) | A17 Pro | 8 GB | Sí (Apple9) | Bien |
  | Air M1 y posteriores, Pro 2021 y posteriores | M1-M5 | 8-16 GB | Sí | Bien; el objetivo de las pruebas |

  **Texturas BC (DXT1/3/5):** Sims 2 guarda casi todas sus texturas así. En iPadOS solo "algunos"
  equipos Apple7/Apple8 las soportan (en la práctica los de chip M) y todos desde Apple9 (A17 Pro, M3+)
  (Apple, Metal feature sets). Sin ellas, `x86_d3d9_bridge.cpp` ya las descomprime en la CPU a RGBA
  (`SupportsBCTextures()` → falso): funciona, pero una DXT1 ocupa 8 veces más memoria y una DXT5 4 veces.
  En un iPad de 4 GB eso es lo que más pesa, más que la GPU.

  Por eso las pruebas van en un iPad con chip M: si ahí no anda, en los demás tampoco. Las cifras de los
  iPads de 4 y 6 GB son estimaciones hasta medir `os_proc_available_memory()` en uno de ellos.
- **El simulador de iOS no tiene Metal 4** (cabeceras `MTL4*` vacías en el SDK 27.2). Cualquier prueba de
  render va en el iPad. Las pruebas del intérprete podrían correr en el simulador solo si se separa una
  librería de CPU sin `render_core`; no vale la pena, porque el iPad real cubre ambas.
- Los `.metallib` propios (`basic`, `ddraw_present`) ahora se compilan con `-sdk iphoneos` cuando el
  destino es iOS.

## 5. Producto

**Datos del juego (más de 10 GB de la UC).** Recomiendo **copiarlos al contenedor de la app** con un
selector de carpeta de la app Archivos (`UIDocumentPickerViewController` en modo carpeta), con progreso
y espacio libre verificado antes de empezar. Leerlos en su lugar con un marcador de seguridad
(*security-scoped bookmark*, un permiso guardado para volver a abrir una carpeta ajena) evita duplicar
espacio, pero falla si el disco externo se desconecta y agrega latencia al VFS. La importación ya
existe en el Mac con `game_sources`: la shell de iOS solo cambia de dónde viene la carpeta.

**Guardados.** En `Documents/Games/The Sims 2/` del contenedor, visibles en Archivos
(`UIFileSharingEnabled` + `LSSupportsOpeningDocumentsInPlace`). El mismo `ConfigureGameSaveRoot`
apuntando a otra raíz.

**Entrada** (KB: `design-principles/foundations#gestures-as-affordance`,
`design-principles/platform-conventions#ios-vs-ipados-context`):

| Gesto en el iPad | Lo que recibe el juego |
|---|---|
| Toque | Clic izquierdo (posición absoluta, como el ratón) |
| Mantener presionado (0,5 s) | Clic derecho, con una marca visual para que se entienda que pasó |
| Arrastre con un dedo | Arrastre con botón izquierdo (mover objetos en Comprar y Construir) |
| Arrastre con dos dedos | Desplazar la cámara (las flechas del teclado del juego) |
| Pellizco | Rueda del ratón (zoom) |
| Girar con dos dedos | Arrastre con botón central (rotar la cámara) |
| Trackpad / ratón | Tal cual: puntero, clic secundario, rueda, sin traducción |
| Teclado físico | Tal cual, por el camino de `WM_CHAR` que ya existe |

Riesgo de UX: la interfaz del juego está hecha para ratón y muchos botones quedan por debajo del mínimo
táctil (44 pt) en un iPad de 11". Hay que medirlo con capturas del iPad; si queda chica, la salida es
un "modo lupa" al mantener presionado, no reescalar la UI del juego. Además, los gestos del sistema
(deslizar desde los bordes) le ganan al juego: hay que dejar un margen o usar
`preferredScreenEdgesDeferringSystemGestures`.

**Firma e instalación: cómo lo hace NX2Apple** (`~/GitHub/personal-projects/NX2Apple`, commit `c8de838d`).
Firma de código: la marca criptográfica que iOS exige para ejecutar cualquier binario. Ellos ofrecen
tres rutas, y las tres sirven para nosotros:

| Ruta | Cómo funciona en NX2Apple | Qué pide | Para MackyGames |
|---|---|---|---|
| **A. Instalar desde el Mac** (la principal, "Install on device") | `xcodebuild -allowProvisioningUpdates DEVELOPMENT_TEAM=<team> PRODUCT_BUNDLE_IDENTIFIER=<id>` firma la shell con el certificado *Apple Development* del usuario; `xcrun devicectl device install app` la instala y `devicectl device copy to` copia los datos al contenedor, en partes si son muy grandes (`frontend/Sources/NXCore/ShellInstall.swift`, `ShellDataParts.swift`). Un Apple ID sin certificado también sirve: Xcode lo crea en la primera instalación (`Devices.swift`, #87) | Mac, cable o red con el iPad emparejado y Apple ID gratis en Xcode. Con cuenta gratuita el perfil dura **7 días**: se renueva reinstalando desde el Mac; el launcher aparta los `.mobileprovision` viejos para que Xcode pida uno nuevo (`AppSignature.swift`) | **La que recomiendo.** Es el mismo Mac donde se arma el módulo; además los 10 GB de la UC pueden copiarse desde el Mac en vez de por Archivos |
| **B. Actualizar el módulo sin reinstalar** ("hot framework") | Si la shell ya está instalada con el mismo equipo y su perfil tiene más de 24 h, el Mac firma solo el framework nuevo con `codesign` y lo copia a `Documents/Frameworks/.staging-<id>/` con un marcador `.ready`; la shell lo adopta y lo carga con `dlopen` (`ShellHotInstall.swift`). Si falta algo, vuelve a la ruta A | Lo mismo que A | Encaja con `sims2_native.dylib`: una cobertura nueva genera solo el framework, sin reinstalar la app ni tocar los datos |
| **C. IPA sin firmar + sideloader** ("Export as IPA") | `build_ipa.sh` produce una IPA con **firma ad hoc de relleno** (`codesign --force --sign - --entitlements …`) solo para que el sideloader vea el entitlement y lo copie a su propia firma; AltStore, SideStore o Impactor la re-firman con el Apple ID del usuario (`ENTITLEMENTS.md`). Para frameworks sueltos, la shell trae un **firmador Mach-O propio en Swift** que firma en el mismo iPhone con un `.p12` + `.mobileprovision` que el usuario importa en Ajustes (`frontend-ios/Sources/ShellHost/MachOLocalSigner.swift`, 1.036 líneas, CodeDirectory + CMS) | Sideloader en el teléfono; para la firma en el dispositivo, el certificado del usuario exportado como `.p12` | Para amigos sin Xcode. Copiaríamos la firma de relleno, que es barata; el firmador en el dispositivo solo hace falta si el módulo llega al iPad sin pasar por un Mac con Xcode |

Límites del Apple ID gratuito que hay que decirle al usuario: perfiles de 7 días, como máximo 3 apps
instaladas con ese ID al mismo tiempo, y Apple limita cuántos App ID nuevos se crean por semana. Con una
shell para todos los juegos (el modelo de NX2Apple) solo se usa una de esas 3.

**Distribución.** Nada de App Store ni TestFlight al principio: la shell sin el módulo no sirve de nada,
y el módulo no se puede repartir (§3). El usuario instala con la ruta A desde su Mac; la C queda para
cuando haya amigos sin Xcode. Una cuenta pagada (US$99/año) solo quita la renovación semanal; **no es
requisito**.

## 5b. La ruta Metal 3: qué desbloquea en Mac y en iPad

**Qué existe hoy.** "Metal 3" en macky-core es la **ruta clásica** de Metal (cola de comandos y
encoders de siempre, sin los tipos `MTL4*`). El puente D3D9 de Sims 2 (`metal_backend.mm`) ya la trae y
cae en ella sola cuando el equipo no tiene Metal 4; en el Mac se prueba con `MACKY_GPU_LEGACY=1`. Lo que
**no** tiene ruta clásica es `gpu_metal4.mm` (D3D12/DXGI, juegos de 64 bits como Age of Mythology).

**Hallazgo: hoy el Mac pide macOS 27.2.** `sims2-mac/build/TheSims2.app` tiene `minos 27.2` en su
binario (`xcrun vtool -show-build`), aunque su `Info.plist` diga `LSMinimumSystemVersion 14.0`.
`minos` es la versión mínima de macOS con la que el sistema acepta abrir el binario; sale de la
*deployment target* (la versión mínima que se le pide al compilador), y ni macky-core ni sims2-mac la
fijan, así que se usa la del Mac que compila. Además el binario importa las clases `MTL4*` sin
*weak linking* (enlace débil: el programa arranca aunque falte una función y pregunta antes de usarla),
así que tampoco abriría en macOS anterior a 26. **Hoy un amigo con macOS 26 no puede abrirlo.**

**Qué frena cada versión de macOS** (compilación de los 101 archivos con
`-Werror=unguarded-availability-new` contra macOS 13 y 15):

| Destino | Qué falta | Archivos |
|---|---|---|
| macOS 26 (Tahoe) | Nada: solo fijar `CMAKE_OSX_DEPLOYMENT_TARGET=26.0` | CMake |
| macOS 15 (Sequoia) | `gpu_metal4.mm` (19 usos de `MTL4*` sin guarda) y 1 en `shader_aot.mm:768`; compilar ambos con destino 15 y envolver con `@available(macOS 26.0, *)` para que las clases `MTL4*` queden con enlace débil | 2 |
| macOS 13-14 (Ventura, Sonoma) | Lo anterior + `metal_backend.mm:1276` (`MTLAllocation` y residency sets son de macOS 15; ese código solo corre en Metal 4, falta la guarda). `MTLMathModeSafe` ya tiene su alternativa | 3 |

**Qué desbloquea, en concreto:**

| Plataforma | Con Metal 4 (hoy) | Con la ruta clásica completa | Lo que se gana de verdad |
|---|---|---|---|
| Mac Apple Silicon | macOS 26+ (en teoría; en la práctica 27.2+ por el `minos`) | macOS 13+ | **Ningún Mac nuevo**: todos los M1+ pueden instalar macOS 26. Se gana a quien no ha actualizado (se queda en Sequoia, Sonoma o Ventura) |
| Mac Intel | No (Metal 4 es solo Apple Silicon) | La GPU sí (Metal 3 en Intel UHD 630, Iris Plus, AMD Vega/5000/6000) | Haría falta compilar macky para x86_64 y el módulo AOT para Intel: otro proyecto. No lo recomiendo |
| iPad A14-A16 (4-6 GB) | Sí | Sin cambio | Nada: ya tienen Metal 4. Los limita la RAM y que no tienen texturas BC |
| iPad Pro 2018 / 2020 (A12X 4 GB, A12Z 6 GB) | No | Probable: corren iPadOS 26 y la ruta clásica no pide funciones de Metal 3 propiamente (falta auditarla) | **El único iPad que se gana con sentido**, el A12Z de 6 GB; sin texturas BC, así que con memoria justa |
| iPad 8.ª/9.ª gen, Air 3, mini 5 (A12/A13, 3 GB) | No | Probable en GPU | Nada útil: 3 GB no alcanzan para Sims 2 |

**Recomendación:**
1. **Ya, y sin relación con iPad:** fijar `CMAKE_OSX_DEPLOYMENT_TARGET=26.0` (en macky-core, para que lo
   hereden todos los juegos) y comprobar con `vtool` que `minos` quede en 26.0. Son minutos y abre el
   juego a todos los Mac con macOS 26.
2. **Metal clásico para macOS 15:** 1-2 días (guardas en `gpu_metal4.mm` y `shader_aot.mm`). Vale la pena
   solo si hay amigos que no quieren actualizar. Probarlo exige un Mac o una máquina virtual con macOS 15,
   y la GPU de la máquina virtual no sirve para medir.
3. **Metal clásico en iPad:** no por ahora. Solo agrega el iPad Pro 2020 con 6 GB, y sin texturas BC.
   Si se hace, va después de la fase 3 y con un iPad A12Z real para probar.

## 6. Fases y esfuerzo

| Fase | Qué incluye | Esfuerzo | Sale cuando |
|---|---|---|---|
| 0. Spike (esta rama) | Núcleo compila y enlaza para iPad; módulo AOT generado para iOS; informe | Hecha | — |
| 1. Shell mínima en el iPad | SDL2 como xcframework de iOS; target `TheSims2-iOS` en sims2-mac con entitlements, `Info.plist` y firma automática de Xcode (Personal Team, ruta A); `test_x86_hybrid` y `test_d3d9_to_gpu` como app de prueba en el iPad; medir `os_proc_available_memory()` y si `mmap` de 4 GB pasa con y sin `extended-virtual-addressing` | 3-5 días | Las pruebas del intérprete y de Metal 4 pasan en el iPad |
| 2. Primer arranque del juego | `macky_recomp --target ios` (framework + firma); flujo en el Mac "Preparar para iPad" que instala app + módulo (rutas A y B) y copia los datos con `devicectl`, o los importa desde Archivos; raíz del VFS y del registro en el contenedor; VRAM reportada en 1024 MB | 5-8 días | El barrio dibuja en el iPad, como hoy en el Mac |
| 3. Jugable | Gestos táctiles de la tabla; trackpad y teclado; ciclo de vida (pausar GPU y audio en segundo plano y guardar estado); *footprint* y temperatura en una partida de 30 min | 5-10 días | Una partida completa sin cierres, a 30-60 FPS |
| 4. Pulido y reparto | Consola de desarrollo, selector de idioma y exportación de datos con UIKit; tamaño de la UI; IPA con firma de relleno (ruta C) e instrucciones para amigos con su propio Apple ID | 3-5 días | Un amigo lo instala con instrucciones escritas |

**Total: 16-28 días de trabajo, o sea 3 a 5 semanas.** El mayor riesgo está en la fase 1 (memoria y
espacio de direcciones) y se sabe en el primer día con un iPad real: por eso va primero.

## 7. Riesgos abiertos

1. **Espacio de direcciones:** si iOS no deja reservar 4 GB contiguos ni con el entitlement, hay que
   reservar menos (por ejemplo 3 GB) y probar si Sims 2 lo nota en lotes grandes.
2. **`extended-virtual-addressing` con Personal Team:** NX2Apple solo probó `increased-memory-limit`;
   el otro se verifica el primer día de la fase 1.
3. **Calor:** el Mac tiene ventilador y el iPad no. Sims 2 a 60 FPS sostenidos puede bajar de frecuencia
   en 10-15 minutos; un tope de 30 FPS en batería es la salida barata.
4. **UI pequeña para el dedo:** ver §5.
5. **Ciclo de vida:** iOS puede cerrar la app en segundo plano sin avisar. Sims 2 no guarda solo; hay
   que avisar al usuario o forzar un guardado al ir a segundo plano (mensaje `WM_ACTIVATEAPP` al juego).

## Cómo reproducir

```bash
# Núcleo para iPad (sin herramientas ni pruebas; SDL2 solo como cabeceras)
cmake -S . -B build-ios -G Ninja -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 -DCMAKE_BUILD_TYPE=Release
cmake --build build-ios --target macky_core
```

```bash
# Módulo AOT de Sims 2 para iOS (con un macky_recomp de Mac ya compilado); nunca va al repo
CXX="xcrun -sdk iphoneos clang++ -target arm64-apple-ios26.0" build/macky_recomp ~/Downloads/rld-s2mg/Sims2EP9.exe \
  --coverage "$HOME/Library/Application Support/MackyGames/TheSims2/coverage-rld-s2mg" \
  --lift-section .securom --out /tmp/sims2_native_ios.dylib --work-dir /tmp/macky_recomp_ios
```

## Verificación en Mac

Esta rama compilada para macOS (Release, herramientas y pruebas) con `ctest -j6`: **63/63 en verde**.
Las ramas de Mac quedaron idénticas: cada cambio está bajo `#if TARGET_OS_OSX` o `MACKY_IOS`.

## Fuentes

- Apple, [Support for Metal on Apple devices](https://support.apple.com/102894)
- Apple, [Metal feature sets](https://developer.apple.com/metal/feature-sets) (texturas BC en Apple7/Apple8 "algunos" equipos, Apple9 todos)
- Apple Developer Forums, [Metal 3 Support?](https://developers.apple.com/forums/thread/712565) (lista de GPU con Metal 3)
- MacRumors, [Apple Says iPadOS 26 is Compatible With These iPad Models](https://www.macrumors.com/2025/06/09/ipados-26-compatible-ipads/) (A12 en adelante)
- Apple, WWDC25 [Discover Metal 4](https://developer.apple.com/videos/play/wwdc2025/205/)
- Apple, [com.apple.developer.kernel.increased-memory-limit](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.developer.kernel.increased-memory-limit)
- Apple Developer Forums, [Which memory entitlements can an independent iOS developer use?](https://developer.apple.com/forums/thread/858620)
- MacRumors, [iPadOS 15 Allows Apps to Use Up to 12GB of RAM](https://www.macrumors.com/2021/09/17/ipados-15-up-to-12gb-ram-high-end-ipad-pro/)
- NX2Apple, `notes/probe-dlopen.md` (sonda de `dlopen` en un iPhone con sideload), `ENTITLEMENTS.md`
  (presupuesto de memoria medido y qué sideloaders conservan el entitlement), `README.md` ("The iPhone
  and iPad app") y `frontend/Sources/NXCore/{ShellInstall,ShellHotInstall,AppSignature,Devices}.swift`

# EA: qué aprendemos de Maxima y Kyber

Leído el 2026-12-02 en el código de Maxima `cbde5f0` y Kyber `2fd075d`. No se compiló, no se inició sesión y no se abrió ningún archivo de licencia. Datos con fuente: `kb search "EA licencia"` (`knowledge/ea/maxima-and-kyber.md`).

## Respuesta corta

- **Maxima sirve mucho como mapa.** Muestra el camino completo: sesión, licencia, descarga y arranque.
- **Kyber aporta poco.** Para sesión y arranque usa Maxima por dentro. Lo propio son dos consultas de su servidor: comprobar la firma de la identidad y preguntar si la cuenta está vetada.
- **No se copia código.** Los dos son GPL-3.0. Tampoco se copian sus claves ni su secreto de cliente.
- **No sirve tal cual en nuestros Mac.** El código que identifica la CPU solo compila para x86, y todo arranque en Unix pasa por Wine.

## Cómo se habla con EA

1. **Sesión.** El navegador abre la página de EA. El usuario entra ahí y EA devuelve un código que se cambia por un *token* (pase temporal). La app no ve la contraseña.
2. **Licencia (OOA).** Se piden los derechos del juego con tres datos: token, número del contenido y huella de la máquina. EA responde un XML cifrado y firmado.
3. **Archivo `.dlf`.** Esa respuesta se guarda en `ProgramData/Electronic Arts/EA Services/License/<contenido>.dlf`.
4. **Arranque.** El juego recibe unas 20 variables de entorno. `Activation.dll` lee la licencia.
5. **LSX.** Los juegos con el SDK de Origin hablan además con el lanzador por TCP local, puerto 3216.

## Lo que coincide con Sims 2 Ultimate Collection

| Dato | Observado en la copia de este Mac | Qué indica |
|---|---|---|
| Contenido | `installerdata.xml` lista `1014457` | Es el nombre del `.dlf` que hay en la botella |
| Licencia | `1014457.dlf`, 577 bytes | 65 + 512: encaja con firma + bloque cifrado (solo se miró el tamaño) |
| `Activation.dll` | Versión 5.0.1.35 | Maxima usaría su receta 4 de huella |
| SDK de Origin | `enableOriginInGameAPI="0"` | Es probable que no use LSX |
| Red | `Activation.dll` no importa ninguna librería de red de forma estática | Es probable que otro proceso pida la licencia; puede cargar DLL en ejecución (importa `LoadLibrary`) |
| Manifiesto | `DiPManifest` 4.0 | Es el formato que Maxima sabe leer; la descarga no se probó |

**Hipótesis inicial (corregida por la prueba de abajo):** con un `.dlf` legítimo cuya huella coincida, `Activation.dll` podría validar sin hablar con nadie. Falta probarlo.

## El problema difícil: la huella

La licencia queda atada a una máquina. `Activation.dll` calcula la huella con lo que *nuestro* Windows simulado responde (placa, BIOS, disco C:, GPU, CPU). La huella de la licencia tiene que ser la misma.

- Esto necesita valores **fijos y propios de cada Mac**, iguales en todas las corridas.
- El `.dlf` de la botella lleva la huella de la botella. **No se imita otra máquina para reutilizarlo:** se pide una licencia para esta.
- Las respuestas de hoy de nuestros shims hay que medirlas. Cambiarlas después puede invalidar la licencia.

## Caminos

| Camino | A favor | En contra |
|---|---|---|
| **A. EA App oficial en una botella pide la licencia** | La valida el programa de EA | Huella distinta a la nuestra; no está probado que se puedan conectar |
| **A2. EA app para Mac pide la licencia** | Programa oficial, nativo, con sesión del usuario y canal LSX | No descarga Sims 2 ("Available on Windows"); sin confirmar que entregue su licencia o cree `.dlf` |
| **B. Conector propio (`ea-bridge`)** | Nativo, sin botella, sirve a todo juego de EA | Se presenta como EA Desktop con credenciales de EA: riesgo para la cuenta y legal |
| **C. Maxima como programa aparte** | Ya está escrito | Mismo riesgo que B; hay que portarlo a ARM64 |
| **D. Discos o Steam** | No toca EA | No cubre a quien solo compró en EA |

**Recomendación:** empezar por la prueba local de `Activation.dll`, que sirve para A, B y C y no contacta a EA. No construir B ni C hasta que Esteban decida el riesgo de las condiciones de EA.

## Qué reutilizar (la idea, escrita por nosotros)

- Sesión en el navegador con PKCE (prueba de que quien pide el token es quien abrió la sesión).
- Detección: carpeta `Core`, versión de `Activation.dll`, `contentID` y `featureFlags` de `installerdata.xml`.
- Saber si un juego necesita OOA, LSX o los dos **antes** de empezar el port.
- Descarga por partes de un ZIP remoto y reanudación por archivo.

## Qué no repetir

| Hacen | Nosotros |
|---|---|
| Guardan el token en `auth.toml` sin cifrar | Llavero de macOS |
| Escriben licencia y token en el log de depuración | Nunca en logs ni en el zip de diagnóstico |
| Mandan token o contraseña en la URL de la licencia | Nunca la contraseña; token solo si EA lo exige ahí |
| Huella con valores de relleno en Unix | Valores reales y estables |
| Kyber responde "no vetado" si la consulta falla | Un fallo se muestra como fallo |

## Condiciones de EA

Según el [acuerdo de usuario](https://www.ea.com/legal/user-agreement) (leído el 2026-12-02, casi completo; lectura nuestra, no asesoría legal):

- Los lanzadores de terceros no aparecen nombrados.
- La sección 2 limita la ingeniería inversa. La 7.A termina la licencia de quien intente eludir sus protecciones.
- La sección 8 permite suspender la cuenta y quitar juegos, sin reembolso.
- B y C quedan en zona gris. No encontramos bloqueos a usuarios de Maxima o Kyber, pero eso no prueba que sea seguro.

**Sin confirmar:** si los dueños de Ultimate Collection todavía la pueden descargar y activar. No hallamos reportes de Maxima con Sims 2. El [soporte ARM64](https://github.com/ArmchairDevelopers/Maxima/issues/49) sigue abierto.

## EA app para Mac (observada el 2026-12-02)

Versión 13.841.0.6354, con la sesión iniciada por Esteban. Se miraron nombres, tamaños, puertos y textos del programa. No se leyeron tokens, registros ni licencias.

| Dato | Evidencia |
|---|---|
| Corre nativa en ARM64 | `vmmap`: `Code Type: ARM64` |
| Escucha en 3216 y 3217 | `lsof`, solo en 127.0.0.1 |
| Saluda por LSX sin que haya un juego abierto | Conexión a 3216 sin enviar nada: `Challenge` versión `13,841,0,6354`, terminado en byte cero. En 3217 no hubo saludo en 3 s |
| Tiene código LSX con `RequestLicense` | Textos de `EADesktop` |
| Conoce las mismas variables de arranque | `EALsxPort`, `EALicenseToken`, `EAAccessTokenJWS` |
| Pide licencias con huella | `machineHash`, `createLicenseRequest`, `License files valid` |
| Pide versiones de PC y Mac | `availableBuilds(... platforms: [PC, MAC])` |
| No hay archivos `.dlf` en las carpetas revisadas | Ningún juego instalado todavía |
| Los textos `.dlf` y `novafusion` no aparecen | Pueden estar cifrados o armados en ejecución |

**Resultado en la biblioteca (captura de Esteban, 2026-12-02):** *The Sims 2* Ultimate Collection aparece en "Unavailable games", con "Available on Windows", y no deja descargarlo. La app reconoce el juego en la cuenta, pero **no sirve como fuente de descarga**. Lo mismo muestra para SimCity, SimCity 2000, The Sims 3, FIFA 10, NFS SHIFT y Plants vs. Zombies; en "My Mac games" solo aparece The Sims 4.

El bloqueo se ve en la interfaz; no sabemos si EA también niega la licencia en su servidor. Recomendación: no parchear la app (ver abajo). Queda abierto si una app externa puede pedirle algo por un canal que EA permita.

### ¿Un parche como NotProton?

Comparado con NotProton `135d9ba` (solo lectura; no se modificó ninguna app):

| | Steam + NotProton | EA app para Mac 13.841 |
|---|---|---|
| Función para juegos de Windows | Steam Play ya está en Steam de Mac; NotProton la enciende (README) | No se encontró una equivalente en los textos del programa |
| Cargar código propio | El Steam instalado no tiene `runtime` en su firma | Firma con `runtime` (hardened runtime) y sin permisos extra: macOS ignora `DYLD_INSERT_LIBRARIES`; habría que volver a firmar la app |
| Después de bajar | El parche conecta Wine | El manifiesto de Sims 2 nombra `touchup.exe`, de Windows |

Es posible en teoría, pero no se recomienda: cada versión de la app puede romperlo, se altera un programa conectado a la cuenta y bajar los archivos no resuelve la licencia. Aclaración: el aviso "Available on Windows" es un límite de plataforma; no está probado que sea una protección anticopia.

## Prueba local de `Activation.dll` (2026-12-02)

Rama `ea-activation` (macky-core y sims2-mac, salidas de `steam-cliente`), sonda `ea_activation_probe`. Copia temporal del exe y `Core`, sin licencia ni cuenta. Procesos y sockets bloqueados; las comprobaciones de firma responden "sin firma".

| Paso | Observado |
|---|---|
| Carga | `Activation.dll` en `0x10000000`; `msvcr120`/`msvcp120` reales corren traducidas |
| Faltaba | `rep ret` (`F3 C3`) y varios shims; los shims de la sonda son de diagnóstico |
| Lee | Solo se vio abrir `Sims2EP9.exe`; ningún `.dlf` antes del paso siguiente |
| Memoria | Mutex `CoreXProcState` y un bloque de memoria compartida sin nombre |
| Abre | `"C:\TSBin\\Core\ActivationUI.exe" /SMOID=768`, heredando handles |
| Al fallar | `ExitProcess(0x186a1)` tras 478.836 pasos |

`ActivationUI.exe` (32 bits, EA, 2017) importa WinHTTP y contiene `%s/licenses?`, `&machineHash=`, `&ea_eadmtoken=` y `origin2://game/launch/...`. **Indica que es quien pide la licencia.** No se ejecutó.

Esto corrige la hipótesis inicial: con una copia sin licencia, `Activation.dll` pasa primero por `ActivationUI.exe`. No se probó con licencia ni qué viaja por la memoria compartida. Tampoco se sabe quién vuelve a comprobar la huella.

## Caminos después de la prueba

| Camino | Qué hace cada parte | Qué falta probar |
|---|---|---|
| **1. `ActivationUI.exe` en la botella** (elegido para probar) | La EA App y `ActivationUI` oficiales validan; el juego corre nativo y recibe el resultado por un puente de memoria | Si basta copiar esa memoria; si el juego vuelve a comprobar la huella |
| **2. `ActivationUI.exe` traducido** | Sin botella para jugar | Qt 4, WinHTTP, COM y de dónde sale el token |
| **3. Cliente propio** | Reemplaza a EA | Condiciones y credenciales de EA: no se hace por ahora |

El puente solo transporta lo que produce el programa de EA; nunca fabrica una respuesta.

**Decisión de Esteban (2026-12-02):** la botella se permite solo para descargar y validar, nunca para correr el juego. También aprobó probar `ActivationUI.exe` con la EA App de la botella y su cuenta.

## Siguiente paso

Comprobar el camino 1: `ActivationUI.exe` de la botella con un bloque compartido, sin el juego, para ver qué datos usa. Requiere abrir la EA App de la botella con la cuenta de Esteban, así que se pide permiso antes.

## Preparación del camino 1 (2026-12-02)

- El bloque compartido mide 4096 bytes, con unos 368 de datos codificados. No se descifra: se entrega igual. La sonda lo guarda con `MACKY_EA_BLOCK=<archivo>` (fuera de git).
- `tools/ea_probe/puente.c` (sims2-mac, rama `ea-activation`) lo pasa a un ayudante de la botella. Solo reporta en qué posiciones cambió, nunca los valores. Ensayado con `hostname.exe`: abre, hereda y reporta la salida.
- La EA App de Mac usa el puerto 3216: hay que cerrarla antes de abrir la de la botella.
- La botella está en CrossOver Preview; `CX_BOTTLE_PATH` indica su carpeta.
- **Falta:** ejecutar `ActivationUI.exe` con la EA App de la botella abierta. El bloque se creó con `C:\TSBin` como ruta del juego; puede no servir con la ruta de la botella.

## `ActivationUI.exe` en la botella (2026-12-02)

Con la EA App de la botella abierta y la sesión iniciada por Esteban:

- **Observado:** `ActivationUI.exe` abrió con nuestro bloque, lo cambió en dos tandas y salió con código `0` a los 551 ms. Se registraron posiciones, no valores.
- **Observado:** a la misma hora apareció `Sims2EP9.exe` en la botella, junto a `compatibility32/EADesktop.exe`. La sonda no lo abre. No se vio su proceso padre.
- **Observado:** ningún `.dlf` de la carpeta `License` cambió en esos 10 minutos (solo se miró la fecha).
- **Inferido:** `ActivationUI.exe` pide a la EA App que abra el juego (contiene `origin2://game/launch/...`). Encaja, pero no está probado.
- **No probado:** si el código `0` significa licencia válida; si la respuesta le sirve al juego nativo; si el guardián acepta otra huella.

**No repetir** sin evitar que se abra el juego: la excepción de la botella es solo para descargar y validar.

**Captura de Esteban:** el juego abierto en la botella mostró su propio error "No se ha encontrado ningún adaptador gráfico compatible con DirectX 9.0c". Es posterior al arranque y anterior a dibujar. **Inferido:** pasó la comprobación de EA, porque el código del juego va protegido hasta validar; falta confirmar que el texto lo muestra ese código. El fallo gráfico es de la botella, no del port, y no hace falta arreglarlo.

## Cómo llega la aprobación (solo textos de los programas, 2026-12-02)

Ningún programa se ejecutó; no se leyeron tokens, licencias, registros ni procesos.

| Programa | Textos encontrados | Lectura (inferida) |
|---|---|---|
| `ActivationUI.exe` | `/SMOID=`, `UserEADMToken`, `eadmToken`, `origin2://game/launch/...authCode=`, `%s/licenses?` | Sabe pedir la licencia o pedirle a la EA App que abra el juego |
| `EADesktop.exe` | `&machineHash=`, `Skip requesting license as there is no bundled OOA`, `EALsxPort`, `EALaunchUserAuthToken`, `EAAccessTokenJWS` | La EA App pide la licencia al abrir juegos con OOA y entrega datos de sesión por variables de entorno |
| Maxima (`core/launch.rs`) | Revisa o pide la licencia y después abre el juego con esas variables | Mismo orden |

Resultado: el aviso no viajaría por el bloque de memoria solamente. Al abrir el juego llegan dos cosas: la licencia `.dlf` ya pedida y las variables de sesión. El bloque no bastaría.

**Riesgo principal:** la licencia queda atada a la huella que ve la EA App en la botella. Sigue vigente no imitar otra máquina. Solo sirve si nuestro runtime y Wine, reportando cada uno los datos reales del Mac, dan la misma huella: no está probado.

**Siguiente prueba:** comparar qué datos de equipo reportan ambos y anotar solo "igual" o "distinto", sin guardar valores ni cambiar lo que reportan.

## Comparación de huellas (2026-12-02)

Datos elegidos según Maxima (`core/auth/hardware.rs`). Botella: leída dos veces con un programa propio de 32 bits, sin guardar ni mostrar valores. Nuestro runtime: respuestas leídas en el código, no ejecutadas.

| Dato | Resultado |
|---|---|
| Fabricante de CPU | Igual |
| Nombre del equipo; CPUID 1 (`EAX`, `ECX`, `EDX`) | Distinto |
| Serie del disco | Nuestro `GetVolumeInformation` no la escribe; la botella sí responde |
| Placa, BIOS, sistema y GPU por WMI (7 datos) | La botella responde; nosotros no tenemos WMI (`CoCreateInstance` da `E_NOINTERFACE`) |

Los 13 datos de la botella no cambiaron entre las dos lecturas. WMI es la consulta de Windows para datos del equipo.

**Conclusión:** con lo que hay hoy las huellas no coincidirían. `MACKY-MAC` y la CPU son valores fijos y genéricos, no datos del Mac. No se probó qué versión de huella usa Sims 2 ni que el guardián la revise en el juego nativo. Copiar los valores de la botella sería imitar otra máquina: no se hace. **Camino 1 detenido.**

**Alternativa por estudiar (camino 2):** que `ActivationUI.exe` corra en nuestro runtime y pida su propia licencia. Antes, el runtime tendría que reportar datos reales y estables del Mac, y hay que ver si acepta la sesión sin la EA App.

# Plantilla: análisis del original

Copia este archivo a `<juego>-mac/docs/analisis.md` y llénalo **antes de escribir código o escoger stack**. Cada dato lleva su evidencia: el comando que lo mostró, la dirección `0x…`, el archivo o la captura. Si algo no se pudo averiguar, escribe "sin confirmar" y por qué. No lo rellenes con una suposición.

El análisis es de solo lectura sobre la copia del usuario. Nada de lo extraído va al repo.

---

## 1. Identidad

| Campo | Valor | Evidencia |
|---|---|---|
| Juego y edición | | |
| Tienda y versión (Steam AppID / build, GOG, disco) | | |
| Ejecutable(s) principal(es) | | |
| Arquitectura (x86 / x64) | | |
| Motor | | |

## 2. CPU (para la recompilación estática)

Esto decide si el juego va por estática o si hace falta híbrida ([Estrategia de CPU](../PLAN.md#-estrategia-de-cpu)).

| Campo | Valor | Evidencia |
|---|---|---|
| Arquitectura y conjunto de instrucciones (x87, SSE, AVX, …) | | |
| Tablas que ayudan a descubrir el código (`.pdata`, relocalizaciones, exportaciones, vtables) | | |
| Saltos indirectos difíciles (tablas de salto, punteros a función calculados) | | |
| Código generado en ejecución (JIT propio, scripts compilados) | | |
| Protección o empaquetado del ejecutable (packers, DRM, antitrampas) | | |
| Hilos y memoria compartida (cuántos hilos, qué comparten: decide si hacen falta barreras TSO) | | |
| Resultado de la primera prueba estática: % del código descubierto | | |
| Vía elegida (estática / híbrida) y por qué | | |

## 3. DLLs que importa

Una fila por DLL, incluidas las que trae el juego. Las de sistema dicen qué hay que traducir; las propias dicen qué viene con el juego.

| DLL | De quién (Windows, juego, terceros) | Para qué | Funciones o interfaces que usa |
|---|---|---|---|
| | | | |

## 4. Gráficos

| Campo | Valor | Evidencia |
|---|---|---|
| API (DirectDraw, D3D8, D3D9, D3D11, D3D12, OpenGL, Vulkan) | | |
| Formato y versión de shaders (DXBC, DXIL, bytecode D3D9) | | |
| Dónde están los shaders y cuántos son | | |
| Resoluciones y modos de ventana | | |

## 5. Audio, entrada y video

| Campo | Valor | Evidencia |
|---|---|---|
| Audio (DirectSound, XAudio2, Wwise, FMOD, …) | | |
| Entrada (DirectInput, XInput, Raw Input, …) | | |
| Video (Bink, AVI, …) | | |

## 6. Plataforma y cuenta

| Campo | Valor | Evidencia |
|---|---|---|
| Steam (`steam_api*.dll`, funciones que usa) | | |
| Cuenta de Microsoft / Xbox (WebView2, XAL, GDK, …) | | |
| Antitrampas o DRM | | |
| Red y multijugador | | |

## 7. Datos y rutas

| Campo | Valor | Evidencia |
|---|---|---|
| Formatos de archivo propios | | |
| Dónde guarda partidas | | |
| Dónde guarda configuración (archivos, Registro) | | |

## 8. Dependencias y dueño (paso 4 de *Juego nuevo*)

Cada dependencia de arriba termina aquí con su dueño. El análisis no está completo mientras alguna fila no tenga dueño o decisión.

| Dependencia | Dueño (`macky-core`, `steam-bridge`, `xbox-bridge`, este repo, abierto) | Estado (existe, agregado al PLAN, abierto) |
|---|---|---|
| | | |

## 9. Riesgos

Lo que puede bloquear el port: antitrampas, servicios en línea obligatorios, una API sin traducción conocida.

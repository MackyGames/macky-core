# cache-worker (caché compartida)

Worker de Cloudflare **único y multi-juego** de MackyGames: recibe la **caché compartida** **opt-in** (los pipelines que tu Mac ya compiló y la cobertura del código que corre nativo), la guarda en R2 y sirve de vuelta la semilla firmada. Sirve a todos los juegos de la org: lo que cambia por juego es solo la lista permitida (`GAMES` en `wrangler.toml`) y los datos de su repo.

**Estado: nada desplegado.** No existe el bucket ni el Worker en la cuenta. Todo lo de aquí corre local (miniflare) hasta que se autoricen los comandos de [Desplegar](#desplegar).

## Qué se envía (y qué no)

Al **cerrar el juego con normalidad**, solo si la persona eligió "Compartir" una vez (diálogo nativo "¿Compartir tu caché de compilación?", sin botón por defecto y sin volver a preguntar tras un "No compartir"; reversible en *Ayuda > Compartir caché de compilación*), la app manda lo que aprendió desde el último envío:

| Se envía | Ejemplo |
|---|---|
| `game_id`, `exe_sha256`, versión de la app | `sims2-mac`, hash del `.exe` |
| `install_id`: 32 hex aleatorios, creados en el Mac, sin relación con persona ni equipo | `cbf47a13…` |
| Líneas de pipeline `P2` **nuevas**: hashes del bytecode D3D9 y estado fijo (blend, formatos) | `P2\tfc97a041…` |
| Cobertura **nueva**: offsets de instrucciones ejecutadas y aristas `call/br/ret from to`, comprimidas | varint + gzip + base64 |

**No se envía:** archivos ni bytes del juego, rutas, nombre de usuario, logs, modelo del Mac, GPU, versión de macOS, IP (el Worker la usa un instante en memoria para el límite de ritmo y no la guarda), ni nada que identifique a la persona. Cada envío pesa como máximo 256 KB. Las líneas y la cobertura que ya se mandaron no se repiten (la app lleva la cuenta en `~/Library/Application Support/MackyGames/<Juego>/cache_compartida/`).

Se guarda en R2 con la clave `<game_id>/<exe_sha256>/<AAAA-MM-DD>/<install_id>-<hash>.json.gz` y se borra del bucket cuando la importación diaria lo fusiona al repo del juego (ver [Importar](#importar)). Tope total del bucket: 1 GB (configurable); al llegar responde 507 y la app lo reintenta en otro cierre.

**Cómo apagarlo:** *Ayuda > Compartir caché de compilación* (quitar la marca), o `consent=no` en `cache_compartida.cfg`. Sin red o sin URL del Worker (`cache_url=` en `launch.cfg`) no se pregunta ni se envía nada.

La **descarga de semillas firmadas** no depende del consentimiento: solo pide archivos públicos y no manda datos.

## API

| Ruta | Qué hace |
|---|---|
| `GET /v1/health` | `{"ok":true}` |
| `POST /v1/upload` | JSON estricto (`v`, `game_id`, `exe_sha256`, `app_version`, `install_id`, `pso[]`, `cov{image_size,addrs,edges}`); campos desconocidos → 400 |
| `GET /v1/seed/<game_id>/<exe_sha256>/<archivo>` | sirve `seeds/…` de R2: `version.json`, `version.json.sig`, `pso_manifest.tsv`, `exec.bin.gz`, `edges.txt.gz` |

Respuestas de `/v1/upload`: 200 `ok` o `duplicate`; 400 inválido; 403 juego o exe fuera de la lista; 413 grande; 429 límite; 507 bucket lleno.

### Límites y validación

- Tamaño: 256 KB por envío (`MAX_UPLOAD_BYTES`); ≤ 800 líneas P2 (≤ 600 bytes cada una), ≤ 100 000 direcciones y ≤ 20 000 aristas; descompresión limitada a 1 MB por flujo (anti bomba gzip).
- Cada línea `P2`: misma validación que `macky::ParsePipelineKey` (versión, 20 campos, rangos, FNV-1a de 32 bits). Las direcciones deben ser crecientes y caer dentro de `image_size`; cada arista debe cumplir `^(br|call|icall|ijmp|ret) hex hex$`.
- `game_id` → lista de `exe_sha256` válidos en `GAMES`. `scripts/sincronizar_juegos.py` la regenera desde el `data/exe_sha256.txt` de cada repo de juego (game_id = nombre de la carpeta del repo).
- Ritmo: **Rate Limiting binding** (`RL_IP` 30/min, `RL_INSTALL` 6/min). Se eligió porque está disponible en todos los planes y no requiere crear nada (KV gratis solo tiene 1000 escrituras al día y es eventual). Cuenta por ubicación, así que frena ráfagas pero no es exacto; el tope exacto es `DAILY_UPLOADS_PER_INSTALL` (20 al día por `install_id`, contado con `list` de R2). La IP solo se pasa al binding.
- Dedupe: misma instalación y mismo contenido el mismo día → misma clave → `duplicate`.
- Almacenamiento: `MAX_TOTAL_BYTES` (1 GB). El total se lleva en `_control/total.json` y se **recuenta con `list` cada 10 min**, así lo que el importador borra libera el tope solo.

### Lifecycle de R2 (opcional, red de seguridad)

El importador ya borra lo fusionado (`--borrar-pendientes`). Como respaldo, que lo no importado caduque a los 30 días (solo los prefijos de juegos; `seeds/` y `_control/` no caducan):

```bash
npx wrangler r2 bucket lifecycle add macky-cache caducar-sims2-mac sims2-mac/ --expire-days 30
```
(una regla por juego).

## Desarrollo local (no toca la cuenta)

```bash
cd macky-core/infra/cache-worker
npm ci
npm test            # vitest + @cloudflare/vitest-plugin: workerd/miniflare local, R2 y rate limit simulados
npm run typecheck
npx wrangler dev --local   # Worker local con R2 simulado en .wrangler/
```

Versiones fijadas en `package.json` (`package-lock.json` incluido). No hay secretos en el repo.

## Desplegar

Nada de esto se ha corrido. Cada comando necesita permiso explícito del dueño de la cuenta (ya hecho `npx wrangler login`):

```bash
cd macky-core/infra/cache-worker
# 0. Lista permitida desde los repos de los juegos (solo edita wrangler.toml, local)
python3 -I scripts/sincronizar_juegos.py ../../../sims2-mac     # + un argumento por juego
# 1. Crea el bucket de R2 (único, multi-juego)
npx wrangler r2 bucket create macky-cache
# 2. Sube el Worker: crea macky-cache en workers.dev, enlaza el bucket y los dos Rate Limiting bindings
npx wrangler deploy
# 3. Comprobar (solo lectura)
curl https://macky-cache.<tu-subdominio>.workers.dev/v1/health
```

No hay KV ni secretos. Después, en `launch.cfg` de cada Mac de prueba: `cache_url=https://macky-cache.<tu-subdominio>.workers.dev` (o poner la URL como constante por defecto del juego).

Token de R2 para el importador (panel de Cloudflare > R2 > *Manage API tokens* > Object Read & Write, limitado al bucket `macky-cache`):

```bash
security add-generic-password -s macky-r2-account-id -a "$USER" -w '<account id>'
security add-generic-password -s macky-r2-access-key-id -a "$USER" -w '<access key id>'
security add-generic-password -s macky-r2-secret-access-key -a "$USER" -w '<secret>'
```
(o las variables `R2_ACCOUNT_ID`, `R2_ACCESS_KEY_ID`, `R2_SECRET_ACCESS_KEY`; en GitHub, *secrets* con esos nombres).

## Importar

```bash
# Vista previa (no escribe nada); con R2_* en el entorno o en el llavero
macky-core/tools/importar_datos_amigos --desde-r2 --juego sims2-mac
# Aplicar al repo del juego (data/pso_manifest.tsv y data/coverage/<sha256>/)
macky-core/tools/importar_datos_amigos --desde-r2 --juego sims2-mac --apply
# Borrar del bucket lo ya fusionado (libera el tope)
macky-core/tools/importar_datos_amigos --desde-r2 --juego sims2-mac --borrar-pendientes
```

Origen del bucket: la **API S3 de R2** (variables arriba; stdlib de Python, firma SigV4, nada que instalar) o **wrangler** (`--claves archivo`, una clave por línea, porque `wrangler r2 object` solo tiene `get/put/delete`, no `list`); `--r2-dir carpeta` usa una copia local. Lo ya importado o rechazado se anota en `~/Library/Application Support/MackyGames/importar_datos_amigos/r2_importados.txt` (fuera del repo) y no se vuelve a bajar. La validación es la de los zips (`macky_pso_seed`, exe permitido, cobertura del mismo tamaño).

### Tarea diaria y semilla firmada

`tools/importar_cache_diaria.sh --juego <repo>` imports on a `chore/cache-import-<date>` branch in fresh worktrees, builds and runs `ctest`. **Only if it passes** it commits, pushes that branch and opens a PR (or, for a repo without a remote, leaves the branch for a local merge). It never touches `main`: the PR is merged when Esteban asks for it (org `AGENTS.md`, *Branches, commits and PRs*). After the merge, clear the bucket with `--borrar-pendientes` and publish the signed seed with `publicar` (commands below). If anything fails it keeps the branch and a log in `~/Library/Logs/MackyGames/`, touching neither `main` nor the bucket.

launchd (no instalado):

```bash
sed "s#__MACKYGAMES__#$HOME/GitHub/MackyGames#g; s#__HOME__#$HOME#g" \
  macky-core/infra/cache-worker/launchd/com.mackygames.cache-import.plist \
  > ~/Library/LaunchAgents/com.mackygames.cache-import.plist
launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/com.mackygames.cache-import.plist   # cargar
launchctl bootout gui/$(id -u)/com.mackygames.cache-import                                   # descargar
```

### Global daily import in GitHub Actions (`.github/workflows/cache-import.yml`)

The same script runs every day in macky-core's Actions, on ubuntu, for every game in `GAMES` (the matrix comes from `scripts/sincronizar_juegos.py --matrix`), and by hand with *Run workflow* (optional `game`):

1. **import**: builds `macky_pso_seed` and `macky_semilla` without CMake (`tools/ci/build_seed_tools.sh`; on Linux the hashes come from OpenSSL), downloads the import state from `_control/import-state/<game>.txt` in the bucket (`importar_datos_amigos --estado-r2 bajar`; runners keep nothing between days) and runs `importar_cache_diaria.sh` in `MACKY_MODO=ci`: import, commit and a `chore/cache-import-<date>` PR in the game. No CMake and no `ctest` there: the PR runs the game's own checks. A day with an import PR of that game still open imports nothing.
2. **certify** (macOS, only if some coverage changed): builds `macky_recomp` and runs `x86_certify`. Hosted runners have no game exe, so the module itself is built on each player's Mac (`macky::prepare`) from the new coverage.
3. **merge**: waits for the PR's checks and merges it. This is the **only auto-merge** in the org (Esteban, 2026-12-10). A PR without checks after 10 minutes is left for Esteban with a comment. Then it saves the state and runs `--borrar-pendientes`.
4. **publish**: signs the seed and publishes one release per exe in the game repo, fixed tag `seed-<sha12>`, never *latest*; assets are replaced, `version.json` and `version.json.sig` last. Only this job reads `MACKY_SEED_KEY`.

Secrets live only in macky-core: `R2_ACCOUNT_ID`, `R2_ACCESS_KEY_ID`, `R2_SECRET_ACCESS_KEY`, `MACKY_SEED_KEY`, `MACKY_BOT_PRIVATE_KEY`, and the variable `MACKY_BOT_APP_ID` (GitHub App `mackygames-bot`; its token opens and merges the PRs and publishes the releases). The app keeps downloading seeds from the Worker while the repos are private.

`data/exe_sha256.txt` takes one exe per line: `<sha256> [<edition> [<exe name>]]  # comment` (for example `94ca…cb0 rld-s2mg Sims2EP9.exe`). Edition and exe name are optional, without spaces; the old one-column lines still parse. `GAMES` only carries the hashes; `scripts/sincronizar_juegos.py --list <repo>` shows the three columns.

## Semillas firmadas

Formato por juego y exe (iguales en toda fuente): `version.json` (`format`, `game_id`, `exe_sha256`, `version` monótona, `date`, `files{nombre: sha256}`), `version.json.sig` (Ed25519 sobre los bytes exactos de `version.json`), `pso_manifest.tsv`, `exec.bin.gz`, `edges.txt.gz`. La app (módulo `macky/seed_update.hpp`) los baja al abrir, en segundo plano y con timeout corto, y los aplica solo si la firma verifica, el juego y el exe coinciden, la versión es mayor que la local (menor se rechaza como rollback) y cada sha256 cuadra; une idempotentemente las líneas P2 a `pso_user.tsv` y la cobertura al mapa local, y deja `recompilar.flag` si hubo cobertura nueva (gancho `on_seed`: el `.dylib` se recompila a un archivo nuevo y se activa en el siguiente arranque, nunca en caliente). Sin red o con error sigue con lo que tiene.

Fuentes (una URL base por juego; cambiar de fuente = cambiar la URL, mismo formato y firma):

- Hoy: `<worker>/v1/seed/<game_id>/<exe_sha256>/<archivo>` (R2, prefijo `seeds/`).
- When the repos are public: `https://github.com/MackyGames/<repo>/releases/download/seed-<sha12>/<archivo>` (one release per exe with a fixed tag, never *latest*; no API rate limit). The `cache-import` workflow already publishes there.

Clave de firma (**no se ha generado la real**):

```bash
# Genera la clave privada fuera de cualquier repo (0600, no sobrescribe) y muestra la pública
cmake --build build --target macky_semilla       # los juegos no la compilan por defecto
build/macky_core/macky_semilla keygen          # por defecto ~/Library/Application Support/MackyGames/keys/semilla.key
# Pega la pública (64 hex) en kSeedPublicKeyHex de src/main.cpp del juego (o en su Options)
build/macky_core/macky_semilla clave-publica
# Primera publicación (R2): arma y firma desde <repo>/data/ y sube a seeds/
tools/importar_cache_diaria.sh --juego sims2-mac publicar
#   equivale a, por cada exe de data/exe_sha256.txt:
build/macky_core/macky_semilla publicar --juego sims2-mac --sha256 <exe_sha256> --out /tmp/semilla
for f in /tmp/semilla/*; do npx wrangler r2 object put macky-cache/seeds/sims2-mac/<exe_sha256>/$(basename $f) --file $f --remote; done
```
Haz copia de seguridad de la clave privada: si se pierde hay que sacar una app nueva con otra pública.

# INDEX — macky-core knowledge

> Router for this repo's knowledge. `kb search` includes it when run from this repo.
> Facts from reference projects (DirectX, Metal, binary translation). Each rule cites its source.
> What macky-core decides from them lives in `docs/`, not here.

| Base | File | What for |
|---|---|---|
| nx2apple | `nx2apple/pipelines-and-prewarm.md` | Metal pipelines in NX2Apple / nxnative / MacNativeGames: prewarm lists, prepare step, Metal 4 bases, archive files with `.keys`, compaction, invalidation, memory cost, Metal crashes, system Metal cache |
| nx2apple | `nx2apple/recompilation-and-packaging.md` | nxnative rewriter and fingerprinted patches, x86recomp static lifting (x87, memory ordering, distribution), build seeds, Mac app packaging and signing, diagnostics and benchmarks |
| steam | `steam/lsteamclient.md` | Proton/NotProton lsteamclient: steamclient boundary and exports, versioned interface wrapping, libclang thunk generation, Win vs native ABI and pack(4)/pack(8), callback and call-result conversion, calls back into game code, Steam Input, macOS overlay, licenses |
| steam | `steam/launch-integration.md` | Proton steam_helper and NotProton steam-shim/launcher: SteamAppId/SteamGameId, registry keys and files steam_api expects, steam.exe forwarding and restart, SteamStub handshake, anti-cheat runtimes |

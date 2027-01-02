# Changelog

## [0.1.2](https://github.com/MackyGames/macky-core/compare/v0.1.1...v0.1.2) (2027-01-02)


### New

* **cursor:** trace SetCursor, ShowCursor and the D3D9 device cursor ([#119](https://github.com/MackyGames/macky-core/issues/119)) ([72649c2](https://github.com/MackyGames/macky-core/commit/72649c26c90284c83c4e921d8f85766d2260195e))
* **guion:** add English script commands and log protocol ([faa758f](https://github.com/MackyGames/macky-core/commit/faa758fc4340c598bdd42f90ce190a42c8a39cb6))
* **guion:** add English script commands and log protocol ([b74a0d6](https://github.com/MackyGames/macky-core/commit/b74a0d68709a8af9cf9cc928f50f271c5650dd26))
* **install:** single-write MoveGame for unpacked .zip copies and DRM copy states ([6222272](https://github.com/MackyGames/macky-core/commit/6222272e96314302470c57dba7c21e44090ff9a1))
* **install:** single-write MoveGame for unpacked zips, whole_program option, and DRM copy states ([6d76b8c](https://github.com/MackyGames/macky-core/commit/6d76b8c7c093d31d7bba325b63ae6060a63ea973))
* **launcher:** Apple's shader converter comes from an address kept in core ([#182](https://github.com/MackyGames/macky-core/issues/182)) ([8d9a82e](https://github.com/MackyGames/macky-core/commit/8d9a82e15ea5c5c506f7ee83ac6bc240a2b8ca9e))
* **launcher:** download Steam games into Steam's steamapps/common ([69ecb44](https://github.com/MackyGames/macky-core/commit/69ecb44537c7bdd6b35cc8eb8973919deee971d9))
* **launcher:** download Windows Steam games natively on ARM64 ([f71207f](https://github.com/MackyGames/macky-core/commit/f71207fe389c084883ff60586121aaf6c3382b8a))
* **launcher:** download Windows Steam games natively on ARM64 ([f64779c](https://github.com/MackyGames/macky-core/commit/f64779c29d9607a4192c326bf8c2ef2b9f2ab26f))
* **launcher:** open Steam automatically before prepare and play ([66ace5c](https://github.com/MackyGames/macky-core/commit/66ace5c9f7bb55f0c77a3330cc0c8e9e68515dae))
* **launcher:** say what will happen before opening Apple's page ([#186](https://github.com/MackyGames/macky-core/issues/186)) ([225cbd1](https://github.com/MackyGames/macky-core/commit/225cbd1ee2ed73adb8de56eb3d6e165338ce11ce))
* **launcher:** unified proportional segmented progress bar for translation steps ([813650e](https://github.com/MackyGames/macky-core/commit/813650ece25ad88fbccc72ba3c427bf539f336a0))
* **launcher:** write appmanifest.acf and add Steam update flow ([c816426](https://github.com/MackyGames/macky-core/commit/c816426f1d69c04f1e420371f60b3376f9c298a4))
* **launcher:** write appmanifest.acf and add Steam update flow ([d92de14](https://github.com/MackyGames/macky-core/commit/d92de14d869f0e7350ba45a8e8c73fbe82681cd0))
* **steam:** auto-fetch Valve steamclient DLLs from CDN ([081105a](https://github.com/MackyGames/macky-core/commit/081105aa1fc965df2b793396c669f57acf24299b))
* **steam:** auto-fetch Valve steamclient DLLs from CDN ([8f4c34b](https://github.com/MackyGames/macky-core/commit/8f4c34b656143fe877642a883b56597c1b2b312d))
* **update:** add opt-in Beta / Stable update channel and signed pre-releases ([81b8957](https://github.com/MackyGames/macky-core/commit/81b895790a7af7f3ba4fba97c0733118f8db401f))
* **update:** opt-in Beta / Stable update channel and signed pre-releases ([79c67de](https://github.com/MackyGames/macky-core/commit/79c67deebe29291cfd0ec5e383a1f2435fd4449e))
* **x64-user32:** implement LoadCursorW from module resources ([#1](https://github.com/MackyGames/macky-core/issues/1)) ([d5b2fa5](https://github.com/MackyGames/macky-core/commit/d5b2fa50c013deadb15e707e269354583bfe5667))
* **x64:** add shared CaptureLogProgress tracker for capture step progress ([173ceda](https://github.com/MackyGames/macky-core/commit/173cedae5d20fd06c60a9bb4c85660407bc5b9f7))


### Fixed

* **dialog:** localize MessageBox button labels via macky::L ([0143dfc](https://github.com/MackyGames/macky-core/commit/0143dfc13d8c63aae5ed41fa322f1a85b666a6f2))
* **dialog:** localize MessageBox button labels via macky::L ([62b0381](https://github.com/MackyGames/macky-core/commit/62b0381c66ef72a02aa55df591891a072647e832))
* **guion:** avoid SDL_TEXTINPUT crash, add chords ([2389e1f](https://github.com/MackyGames/macky-core/commit/2389e1ffc721a9a1c9c1517eed5ece0a874d5bd9))
* **guion:** avoid SDL_TEXTINPUT crash, add chords ([943bb7c](https://github.com/MackyGames/macky-core/commit/943bb7c9b4fc69d4ed1b9b3f35a24686a935fe42))
* **launcher:** prevent PanelToggleStyle from replacing PanelPicker menu labels ([a82115b](https://github.com/MackyGames/macky-core/commit/a82115b79d7d6da6bbe0b1160a7cd2c3499ac9f0))
* **launcher:** show update banner on status screens, in Settings, and recheck on focus ([07aa483](https://github.com/MackyGames/macky-core/commit/07aa4833aa4f365ec26fefd5999a810e9387174b))
* **tools:** record --delete-imported state and accept unknown-exe PSOs ([4001291](https://github.com/MackyGames/macky-core/commit/40012918c71f0f9ecda278d4d02f648d87c783a1))
* **tools:** record --delete-imported state and accept unknown-exe PSOs ([b65a26e](https://github.com/MackyGames/macky-core/commit/b65a26ef0c67b980068f035de918540e36386882))
* **x86:** handle nested SEH exceptions cleanly ([d4bf773](https://github.com/MackyGames/macky-core/commit/d4bf773e1f19df35bbf36480b5336dd86ba73785))
* **x86:** handle nested SEH exceptions cleanly ([506717f](https://github.com/MackyGames/macky-core/commit/506717ff51203c6278e77be03756ca3226d294b7))

## [0.1.1](https://github.com/MackyGames/macky-core/compare/v0.1.0...v0.1.1) (2026-12-29)


### New

* **release:** apps that open on a player's Mac, and unsigned test versions ([218d741](https://github.com/MackyGames/macky-core/commit/218d741885bcc0553f1ec2f0fa65984233ad634c))
* **release:** SDL for macOS 26 inside every app, and no trace of who built it ([f123869](https://github.com/MackyGames/macky-core/commit/f123869dbfa7f503a2cf2098d32602371a628d9b))
* **release:** unsigned test versions as a draft pre-release, with the notice that says so ([b56f670](https://github.com/MackyGames/macky-core/commit/b56f6702cb9700b87d26e7893ee95f6f9f7b141b))


### Fixed

* **release:** bright window for the .dmg of The Sims 2, and the app called by the game's name ([8b3f526](https://github.com/MackyGames/macky-core/commit/8b3f526816e776cc9517579cd097548b6998bddb))
* **shared-cache:** closing the game after a new seed no longer crashes ([17a0ab0](https://github.com/MackyGames/macky-core/commit/17a0ab0e32f4cd745a5db45f30d854f33900680e))
* **steam:** a 32-bit game speaks the language chosen in our app ([5f1719d](https://github.com/MackyGames/macky-core/commit/5f1719da4e58efbc26ad2b5f0ffa2fae69c1e32a))
* **x86:** an exe based above 2 GB gets its memory below 2 GB ([3c45b3f](https://github.com/MackyGames/macky-core/commit/3c45b3f0b2958a6b12764bda080aa38e2fcca6b7))

## 0.1.0 (2026-12-29)


### New

* **launcher:** Send failure reports, an option in Settings ([bc1ae36](https://github.com/MackyGames/macky-core/commit/bc1ae3637ebf9f62f1dedff75f50761a8a4e79de))
* **launcher:** the launcher can be carved in stone, with the expansions at home ([3efe6c8](https://github.com/MackyGames/macky-core/commit/3efe6c8443730d6874104d234223891a1c283e17))
* **release:** every game's .dmg is made by core, with its own volume icon ([b8e4376](https://github.com/MackyGames/macky-core/commit/b8e4376031a0727b782533577dbc12ec43c5d407))
* **release:** refuse an app that opens libraries of the Mac that built it ([77094dd](https://github.com/MackyGames/macky-core/commit/77094ddd4784f91b5c9b8f789ab8be56375b32cb))
* **release:** sign an app and make its .dmg with the game's own window ([21bac38](https://github.com/MackyGames/macky-core/commit/21bac38171b35710d7fd697f440c3084cd0fbc46))
* **release:** sign an app and make its .dmg with the game's own window ([76da6c1](https://github.com/MackyGames/macky-core/commit/76da6c151c69a45bd4534e21eeef873e7413aafe))
* **release:** the volume shows a drive with the app's icon ([3f121c5](https://github.com/MackyGames/macky-core/commit/3f121c5b40fea7f3f9700224a46c6a2487a1e8f2))
* **reports:** failure reports from players who choose to help ([56ac184](https://github.com/MackyGames/macky-core/commit/56ac1842ceb6ba3521315be3e2c1b562487bf969))
* **reports:** failure reports from players who choose to help ([f4e7068](https://github.com/MackyGames/macky-core/commit/f4e70684136d9b93a67b5961b26f6893988403df)), refs [#164](https://github.com/MackyGames/macky-core/issues/164)
* **shared-cache:** Direct3D 12 pipelines for Age of Mythology: Retold ([997c690](https://github.com/MackyGames/macky-core/commit/997c6909d83805527d99b905331f01c76d28e4a0))
* **shared-cache:** games download their signed seed from GitHub ([#178](https://github.com/MackyGames/macky-core/issues/178)) ([1a1d991](https://github.com/MackyGames/macky-core/commit/1a1d991b0af5bf4d69d063cf2c4ae358473a2af4))
* **update:** version and update address per game ([2b5e70c](https://github.com/MackyGames/macky-core/commit/2b5e70c2b141efcea12ca1948b7743063f7051d0))
* **update:** version and update address per game ([5d46e52](https://github.com/MackyGames/macky-core/commit/5d46e524a1e7b4ee60e8d227c606f48c34dd2ac0))


### Fixed

* **ci:** finish the cache import when only one game has results ([#172](https://github.com/MackyGames/macky-core/issues/172)) ([163d1ee](https://github.com/MackyGames/macky-core/commit/163d1ee7055e78372c0214d0c6356dd0fbc1212c))
* **launcher:** Settings scrolls when a long language does not fit ([4d9eb0c](https://github.com/MackyGames/macky-core/commit/4d9eb0c2ee5f1d82765bb07067be50d215fee9e5))
* **reports:** clean the longest names first ([04ca9d5](https://github.com/MackyGames/macky-core/commit/04ca9d5c827f82347fd84eb7ef2ed553774aa0f1))
* **shared-cache:** never rewrite a Direct3D 12 line, append seeds in one write ([ac276ae](https://github.com/MackyGames/macky-core/commit/ac276aea1b69c224efe3e88403314af81a69a5a7))
* **x64:** full screen also when the loading wall cannot be drawn ([32112d6](https://github.com/MackyGames/macky-core/commit/32112d6beb4760214ccccab9622cb85704f5fd7a))

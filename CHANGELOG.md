# Changelog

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

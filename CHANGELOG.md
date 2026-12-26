# Changelog

## [0.4.0](https://github.com/hugoocoto/n2t/compare/v0.3.0...v0.4.0) (2026-12-26)


### ⚠ BREAKING CHANGES

* replace n2t-bridge with "n2t bridge" so onlt n2t have to be on path

### Features

* **cli:** add --version with release version and git revision ([68e4bb2](https://github.com/hugoocoto/n2t/commit/68e4bb2dd88ecbf93541365068730ea753b140c1))
* **cli:** add capabilities, version, simplified --connect and CI updates ([9395c46](https://github.com/hugoocoto/n2t/commit/9395c46e9e71127e896ce10e641e58f7e601b228))
* **cli:** persist optional plugin installs and license the SDK under LGPLv3 ([a067219](https://github.com/hugoocoto/n2t/commit/a067219a40def6be2ce6b5b76574be5c5b004c69))
* fix tab rename ([169ffcb](https://github.com/hugoocoto/n2t/commit/169ffcb0df5f584f4592145fee3bc7ad2ea08e81))
* fps ([592bcc8](https://github.com/hugoocoto/n2t/commit/592bcc8a7182d1648772e02f3c8e7ff0ed84d66f))
* improvements ([3486da4](https://github.com/hugoocoto/n2t/commit/3486da45ff9e73d5f4ca37efb15d5b5928f38318))
* replace n2t-bridge with "n2t bridge" so onlt n2t have to be on path ([4138e9b](https://github.com/hugoocoto/n2t/commit/4138e9b44d9e73cc3800205c80082ad03115614c))
* support wayland gestures and verified linux binaries and improve viewer recovery ([7250856](https://github.com/hugoocoto/n2t/commit/72508569a0b68331a3c391300265f4c8a3a6db45))
* **video:** add experimental hardware-accelerated remote rendering pipeline ([38b9e82](https://github.com/hugoocoto/n2t/commit/38b9e826c869251f7d5714b59f8e15ccb1519c73))
* **video:** trace H.264 negotiation and pipeline selection ([62507f0](https://github.com/hugoocoto/n2t/commit/62507f05234b3da4d508192cb348aeb2f0c64f3e))


### Bug Fixes

* **bench:** count exact game deadlines and complete the credit sweep ([5a1b766](https://github.com/hugoocoto/n2t/commit/5a1b76672d67d1a66a49d78eeade1c49c0fb9134))
* **ci:** fix freebsd fd_count, macos EREMOTEIO and termux ssh check ([0a066f5](https://github.com/hugoocoto/n2t/commit/0a066f535156ffb9111cc420f29c5bd5e7096174))
* **ci:** fix macos, freebsd, termux and launcher test failures ([44dfe18](https://github.com/hugoocoto/n2t/commit/44dfe184ec5a1c06714cc2c016b10a40732f1d65))
* **ci:** replace remaining reallocarray calls and use posix_spawn on android ([a335f1a](https://github.com/hugoocoto/n2t/commit/a335f1a80c2c8b120a008ce4c0c330b0b285db7c))
* **ci:** use trusted temporary directory for video installation tests ([610b981](https://github.com/hugoocoto/n2t/commit/610b981e0fd0d55e267a4e6062d730c8bb34d5ea))
* **clipboard:** restore cross-surface paste in Wayland applications ([2406bbd](https://github.com/hugoocoto/n2t/commit/2406bbd609bd073ef248df55d262573f019e68b5))
* **gui:** preserve H264 decoder when minimized or collapsed ([5ecb990](https://github.com/hugoocoto/n2t/commit/5ecb9904b15acd3dfd5a1e83f8748faeda2b24a8))
* **libn2t:** add procfs descriptor fallback and prefer execveat ([9820a7f](https://github.com/hugoocoto/n2t/commit/9820a7f0636434b04c2cf4d1bdb0820afa6d7170))
* nightly now is latest ([e83e350](https://github.com/hugoocoto/n2t/commit/e83e350a91b0d6cdd1e6d9ae2dafdcd6001981ee))
* restore Termux compatibility and portable TCP_NODELAY checks ([4425ea6](https://github.com/hugoocoto/n2t/commit/4425ea64d5d080a75cd083f95b9b26d7147411b1))
* stabilize video delivery, input synchronization and remote game streaming ([073729c](https://github.com/hugoocoto/n2t/commit/073729c85159d03c31463f321a1d48d8ed8acf9b))
* tolerate delayed child cleanup after failed SSH spawn ([e9ff449](https://github.com/hugoocoto/n2t/commit/e9ff4492d3c69fc0cd5e399fb080fbec2d001d35))
* **transport:** receive complete descriptor batches on macOS ([dff9b36](https://github.com/hugoocoto/n2t/commit/dff9b36cd7d445c394d0320db7faaf2a16272746))
* use a closed port for TCP refusal test on macOS ([1645ee1](https://github.com/hugoocoto/n2t/commit/1645ee1638fb94528f89b1985cab3f0914950ab0))
* **video:** harden descriptor cleanup, window restoration and colorspace transitions ([f2f4433](https://github.com/hugoocoto/n2t/commit/f2f4433579503e81271e120981825fa40c85b02f))
* **video:** include server pipeline selection diagnostics ([219de08](https://github.com/hugoocoto/n2t/commit/219de0810631d0574374f64b37f9056bfd6fa876))
* web color ascent mismatch ([9902f12](https://github.com/hugoocoto/n2t/commit/9902f123869b756f5e1a9a155a3c9d9c3a66f6ac))


### Performance Improvements

* **server:** enable RGB8 replay without ZSTD and for small tiles ([86d7dcf](https://github.com/hugoocoto/n2t/commit/86d7dcfd7f15a7a94ef47bff5b72320eaaaee102))
* **video:** support direct BT.709 and full-range YUV uploads ([4b48fb2](https://github.com/hugoocoto/n2t/commit/4b48fb2dc0dd65930f99573515a127b6bda2a520))

# Changelog

## [0.4.0](https://github.com/hugoocoto/n2t/compare/v0.3.0...v0.4.0) (2026-12-29)


### ⚠ BREAKING CHANGES

* replace n2t-bridge with "n2t bridge" so onlt n2t have to be on path

### Features

* **cli,term:** add terminal automation commands, auto-scroll, and TUI server guard ([0910760](https://github.com/hugoocoto/n2t/commit/09107607c81865d985a8f688bb44c39c9a505ea1))
* **cli:** add --version with release version and git revision ([68e4bb2](https://github.com/hugoocoto/n2t/commit/68e4bb2dd88ecbf93541365068730ea753b140c1))
* **cli:** add capabilities, version, simplified --connect and CI updates ([9395c46](https://github.com/hugoocoto/n2t/commit/9395c46e9e71127e896ce10e641e58f7e601b228))
* **cli:** add portable default profile, full config template, and config update ([8fc6de5](https://github.com/hugoocoto/n2t/commit/8fc6de568d4683cad9bb33268b174b531d5e8123))
* **cli:** persist optional plugin installs and license the SDK under LGPLv3 ([a067219](https://github.com/hugoocoto/n2t/commit/a067219a40def6be2ce6b5b76574be5c5b004c69))
* **config:** add per-plugin colors, Lua require, tabs/term styling, and macOS test fixes ([929026a](https://github.com/hugoocoto/n2t/commit/929026a4115968d9b7df0c38b5db69fb04bdbaec))
* **desktop:** install desktop entry and icon with matching n2t window class ([f8d44e7](https://github.com/hugoocoto/n2t/commit/f8d44e73e93375055e647c666498e7fa8df0dab9))
* fix tab rename ([169ffcb](https://github.com/hugoocoto/n2t/commit/169ffcb0df5f584f4592145fee3bc7ad2ea08e81))
* fps ([592bcc8](https://github.com/hugoocoto/n2t/commit/592bcc8a7182d1648772e02f3c8e7ff0ed84d66f))
* **gui:** add confirmed SSH file drop and clipboard image paste ([58ff8bb](https://github.com/hugoocoto/n2t/commit/58ff8bb9b88fa5c8915bef6457e74285962fc03a))
* **gui:** support terminal text selection edge auto-scroll ([ae5f491](https://github.com/hugoocoto/n2t/commit/ae5f4914ac9a49a69c6863da2a3f80617405e7ac))
* improvements ([3486da4](https://github.com/hugoocoto/n2t/commit/3486da45ff9e73d5f4ca37efb15d5b5928f38318))
* **picker,cli:** add cross-host session search and Live Overview attention filter ([d5a9dbd](https://github.com/hugoocoto/n2t/commit/d5a9dbd45319ed889fdbec27e592e0bf0a1b938a))
* replace n2t-bridge with "n2t bridge" so onlt n2t have to be on path ([4138e9b](https://github.com/hugoocoto/n2t/commit/4138e9b44d9e73cc3800205c80082ad03115614c))
* support wayland gestures and verified linux binaries and improve viewer recovery ([7250856](https://github.com/hugoocoto/n2t/commit/72508569a0b68331a3c391300265f4c8a3a6db45))
* **tabs:** fix top indicator, fit compact height, and add tab pop-out ([6c8875d](https://github.com/hugoocoto/n2t/commit/6c8875d6ae018229367ee3eda704e702b00039a3))
* **term,tabs:** add OSC 7501 terminal activity badges and acknowledgement ([38c6a9e](https://github.com/hugoocoto/n2t/commit/38c6a9e0b00aa1161f8b681a838a2b1bd2cc946e))
* **tui:** add terminal-based draw-list viewer plugin (n2t-tui) ([6a1cfcb](https://github.com/hugoocoto/n2t/commit/6a1cfcbb19d444f71e78175352425cb344044ac8))
* **video:** add experimental hardware-accelerated remote rendering pipeline ([38b9e82](https://github.com/hugoocoto/n2t/commit/38b9e826c869251f7d5714b59f8e15ccb1519c73))
* **video:** diagnose h264 eligibility and admit partial motion ([#2](https://github.com/hugoocoto/n2t/issues/2)) ([51a6e8b](https://github.com/hugoocoto/n2t/commit/51a6e8b528043a6e1f373dff39611ca7bec667bf))
* **video:** trace H.264 negotiation and pipeline selection ([62507f0](https://github.com/hugoocoto/n2t/commit/62507f05234b3da4d508192cb348aeb2f0c64f3e))


### Bug Fixes

* **bench:** count exact game deadlines and complete the credit sweep ([5a1b766](https://github.com/hugoocoto/n2t/commit/5a1b76672d67d1a66a49d78eeade1c49c0fb9134))
* **ci:** fix macos, freebsd, termux and launcher CI failures ([0039932](https://github.com/hugoocoto/n2t/commit/0039932a24a0c2bb61da9249f7cab342b3e43eeb))
* **ci:** use trusted temporary directory for video installation tests ([610b981](https://github.com/hugoocoto/n2t/commit/610b981e0fd0d55e267a4e6062d730c8bb34d5ea))
* **cli,transport:** respect TMPDIR and Termux PREFIX/tmp instead of hardcoded /tmp ([3f53d20](https://github.com/hugoocoto/n2t/commit/3f53d208d7a30ee024abe829fc16fd329693fe72))
* **clipboard:** restore cross-surface paste in Wayland applications ([2406bbd](https://github.com/hugoocoto/n2t/commit/2406bbd609bd073ef248df55d262573f019e68b5))
* **gui:** avoid head -c 0 for empty SSH uploads on BSD/macOS ([a2c406e](https://github.com/hugoocoto/n2t/commit/a2c406e7f7fac145de2c6958febaaed2bbe49490))
* **gui:** preserve H264 decoder when minimized or collapsed ([5ecb990](https://github.com/hugoocoto/n2t/commit/5ecb9904b15acd3dfd5a1e83f8748faeda2b24a8))
* **libn2t:** add procfs descriptor fallback and prefer execveat ([9820a7f](https://github.com/hugoocoto/n2t/commit/9820a7f0636434b04c2cf4d1bdb0820afa6d7170))
* nightly now is latest ([e83e350](https://github.com/hugoocoto/n2t/commit/e83e350a91b0d6cdd1e6d9ae2dafdcd6001981ee))
* restore Termux compatibility and portable TCP_NODELAY checks ([4425ea6](https://github.com/hugoocoto/n2t/commit/4425ea64d5d080a75cd083f95b9b26d7147411b1))
* small change: slop audit remediation and review fixes ([#5](https://github.com/hugoocoto/n2t/issues/5)) ([97343dc](https://github.com/hugoocoto/n2t/commit/97343dce9e1d187a7297d137d88a4f1312648de7))
* stabilize video delivery, input synchronization and remote game streaming ([073729c](https://github.com/hugoocoto/n2t/commit/073729c85159d03c31463f321a1d48d8ed8acf9b))
* **tabs,cli:** restore saved tab state after SSH reconnect ([37453e5](https://github.com/hugoocoto/n2t/commit/37453e5f1827f8e7e3c3eeb390a839d052a08c9a))
* **term:** use local key repeat timer and drop upstream repeats ([ad19f31](https://github.com/hugoocoto/n2t/commit/ad19f317140fb3a7657b552a0596b71960358be5))
* **test:** drain PTY output in test_term finish helper for Darwin ([875430e](https://github.com/hugoocoto/n2t/commit/875430eecff3c56e0f985d71388d582698d13f20))
* **test:** flush sender while stepping peer in test_term socketpair helpers ([84625ed](https://github.com/hugoocoto/n2t/commit/84625ed5ed848b627805ae80f8d0ca92dab31061))
* **tests:** keep desktop title socket writer open on macOS ([9b6795a](https://github.com/hugoocoto/n2t/commit/9b6795a67f2eae2f179e4af75d23c058b24aa4c7))
* tolerate delayed child cleanup after failed SSH spawn ([e9ff449](https://github.com/hugoocoto/n2t/commit/e9ff4492d3c69fc0cd5e399fb080fbec2d001d35))
* **transport:** receive complete descriptor batches on macOS ([dff9b36](https://github.com/hugoocoto/n2t/commit/dff9b36cd7d445c394d0320db7faaf2a16272746))
* **tui,cli:** validate utf8 in tui cells and stop term connect scan at -- ([#4](https://github.com/hugoocoto/n2t/issues/4)) ([73a7a4e](https://github.com/hugoocoto/n2t/commit/73a7a4ed091c50a27aec3a692c629f3231e7a2cb))
* **tui:** define _DARWIN_C_SOURCE for SIGWINCH on macOS ([41c17c6](https://github.com/hugoocoto/n2t/commit/41c17c6529327d76f63fed488aab96ec92bb5221))
* use a closed port for TCP refusal test on macOS ([1645ee1](https://github.com/hugoocoto/n2t/commit/1645ee1638fb94528f89b1985cab3f0914950ab0))
* **video:** harden descriptor cleanup, window restoration and colorspace transitions ([f2f4433](https://github.com/hugoocoto/n2t/commit/f2f4433579503e81271e120981825fa40c85b02f))
* **video:** include server pipeline selection diagnostics ([219de08](https://github.com/hugoocoto/n2t/commit/219de0810631d0574374f64b37f9056bfd6fa876))
* web color ascent mismatch ([9902f12](https://github.com/hugoocoto/n2t/commit/9902f123869b756f5e1a9a155a3c9d9c3a66f6ac))
* **x11,cli:** handle zero codepoints, hash manifest cache, and test spare keycode exhaustion ([63aed29](https://github.com/hugoocoto/n2t/commit/63aed2942d9168258bc1ce3b12e8133fcab42f4d))


### Performance Improvements

* **server:** enable RGB8 replay without ZSTD and for small tiles ([86d7dcf](https://github.com/hugoocoto/n2t/commit/86d7dcfd7f15a7a94ef47bff5b72320eaaaee102))
* **video:** support direct BT.709 and full-range YUV uploads ([4b48fb2](https://github.com/hugoocoto/n2t/commit/4b48fb2dc0dd65930f99573515a127b6bda2a520))

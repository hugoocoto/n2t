# Changelog

## [0.5.0](https://github.com/hugoocoto/n2t/compare/v0.4.0...v0.5.0) (2027-01-02)


### Features

* **android,protocol,cli:** add Jetpack Compose mobile UI, headless desktop-stdio, thumbnails, symbols, and status-bar cutout insets ([6549573](https://github.com/hugoocoto/n2t/commit/654957390da58fea502c021112001ad5cf8e2381))
* **android:** add clipboard sync, single-row dock, LAN+Tailscale failover, and Workspace Hub ([bbf7efb](https://github.com/hugoocoto/n2t/commit/bbf7efb0b7f888a03f899719feac2460338149a4))
* **android:** add Dark Mirror touch-first Android viewer with 1-scan SSH pairing and mobile gestures ([eb7d10e](https://github.com/hugoocoto/n2t/commit/eb7d10eca5d20c8b65f52dba07300cf5e9a20f76))
* **android:** add offline demo mode, privacy policy link, and Play review assets ([867c195](https://github.com/hugoocoto/n2t/commit/867c1954e1e00201fc4f7cffbbd8f2a0a88be986))
* **android:** add opt-in Iroh P2P transport and Dark Mirror UI redesign ([b3413ce](https://github.com/hugoocoto/n2t/commit/b3413ce96781a8156948a047a3798a5745677cb7))
* **android:** align Dark Mirror slate branding, remove offline demo, and move privacy link to footer ([e53331e](https://github.com/hugoocoto/n2t/commit/e53331ef425c7206b6a6a1f0b6d51e6813b94837))
* **android:** map controls pill drag left to previous tab and right to next tab ([2d5b78f](https://github.com/hugoocoto/n2t/commit/2d5b78f64c309af410af260b8ca423f77a90884e))
* **android:** move back-to-hosts arrow from viewer to workspace headers ([8045bad](https://github.com/hugoocoto/n2t/commit/8045bad45d502f0d2ce4f03e6e025229147761b5))
* **android:** unify search bar and add button, add viewer back button, and respect full usable-screen insets ([cec492f](https://github.com/hugoocoto/n2t/commit/cec492f47122fdb40310925f2f3f8e9cf875b9d8))
* automatic Iroh pairing and Android reflection splash ([60c5f59](https://github.com/hugoocoto/n2t/commit/60c5f5916a059bc59cee46fd69a75cb38f55f87c))
* **cli,config:** add config reload, fix reload bugs, and align portable defaults ([9307d56](https://github.com/hugoocoto/n2t/commit/9307d5608041fb80ad5d9e6f81bd3292b78b2d11))
* **cli,iroh,libn2t:** add interactive SSH password fallback and harden desktop Iroh pairing ([43f3881](https://github.com/hugoocoto/n2t/commit/43f388188e31cc5b8b9d7ea3a179565b379672e3))
* **cli,libn2t:** add auto-started n2t-iroh, v3 QR pairing, and zero-config saved desktop hosts ([5a3b406](https://github.com/hugoocoto/n2t/commit/5a3b4062f29dc635df5b4d3c5b9fca83009a9d95))
* **cli,picker:** add n2t desktop-stdio, touch-friendly picker taps, and built-in n2t pair TUI/GUI ([949df48](https://github.com/hugoocoto/n2t/commit/949df484f5742f1a39cce2266061a0661dfcda79))
* **cli:** emit combined v2 LAN and Tailscale pairing QR ([ab910ee](https://github.com/hugoocoto/n2t/commit/ab910ee44194a4cdf4a3597e5fdee453ded7a8c8))
* **cli:** lower pair QR density and add Kitty graphics and truecolor rendering ([abf1966](https://github.com/hugoocoto/n2t/commit/abf1966a13c3d75b1fa6bcc78dd636842f243c43))
* **desktop:** add Dark Mirror branded desktop app icon ([267ea08](https://github.com/hugoocoto/n2t/commit/267ea08d3e70e0bd0c5a76cc105dc061cb12c0d8))
* **iroh:** add opt-in Rust Iroh P2P daemon, stdio dial proxy, and Android JNI transport ([9bdfc38](https://github.com/hugoocoto/n2t/commit/9bdfc38897d33acf6302e37642de98491ae1e1d4))
* **platform,ci:** add Tier 1/2 CI matrix, platform abstraction layer, and CI -Werror ([5a0c772](https://github.com/hugoocoto/n2t/commit/5a0c7724d9a42f3c9eab68245918e47e54bd0393))
* **site:** add Android closed alpha installation page ([0b4c390](https://github.com/hugoocoto/n2t/commit/0b4c390fd84f88f9dc6e90f260181f1b012695fb))
* **site:** redesign responsive header with mobile menu ([a85342a](https://github.com/hugoocoto/n2t/commit/a85342aca1aa52f3ae6faefd70d95285d0618ce4))
* **site:** refine Dark Mirror site with editorial rows, diagrams, real perf bars, and visual compatibility matrix ([a449856](https://github.com/hugoocoto/n2t/commit/a4498565df8ace8ef41662465331c7a6e9b2d11d))


### Bug Fixes

* **android:** canonicalize Iroh enrollment selector and authenticate loopback bridge ([662f332](https://github.com/hugoocoto/n2t/commit/662f3325221fd6c7de933c2214250b0f7b0126dc))
* **android:** migrate iroh JNI bridge to jni 0.22.5 and bump compileSdk to 37.2 ([e3b7bef](https://github.com/hugoocoto/n2t/commit/e3b7befae56b36f55f1a16137c5ba7bd1073e0fa))
* **ci,platform:** stabilize multiplatform builds, tests, and tiered CI ([b5f5705](https://github.com/hugoocoto/n2t/commit/b5f57056ea9835b59a559c90e427684fa6716cb9))
* **ci:** pin commitlint 21.3.0, restore release trigger, fix BSD PTY test, and log Darwin FDs ([c5476a4](https://github.com/hugoocoto/n2t/commit/c5476a4714ea8f20d7eb5ea8b5504e4038bbef5b))
* **ci:** repair macOS/FreeBSD native tests, update commits workflow, and add Dependabot ([1a047a4](https://github.com/hugoocoto/n2t/commit/1a047a4d41ae98e83ec9794f6cef02e0ede73a8e))
* **ci:** repair platform guard, Linux OpenSSH deps, and pairing socket path ([d136ad4](https://github.com/hugoocoto/n2t/commit/d136ad45c40889f79873e579634951ebbc577657))
* **cli,libn2t,ci:** harden saved SSH configs, pin ControlPath, add stdin pair import and Iroh SSH tests ([063770e](https://github.com/hugoocoto/n2t/commit/063770e771239800890558a281e08fc8d2436e3f))
* **desktop:** repair SSH uploads, activity, picker refresh, and pairing ([45e9a27](https://github.com/hugoocoto/n2t/commit/45e9a2792dc1f5021cac3846211508826d85c0ce))
* **iroh:** validate SSH banner, bound EOF drain, and authenticate Android loopback bridge ([ed5d30c](https://github.com/hugoocoto/n2t/commit/ed5d30c4faa20e4d7c352c441052c601c8bc237b))
* **platform,ci:** fix OpenBSD SHM coherence, 32-bit overflow, and CI triggers ([d5a4497](https://github.com/hugoocoto/n2t/commit/d5a449704fc5bd7fd7a56b7c204dd39b5363cfbd))
* **platform:** include remaining platform callers, tests, and bench wiring ([a133dda](https://github.com/hugoocoto/n2t/commit/a133ddac9e88ad181cb0759d26cf010a4319302b))
* **tests:** use n2t_tmp_dir in portable tests for read-only /tmp ([46ce240](https://github.com/hugoocoto/n2t/commit/46ce240e35ac7aba4ccb5aec499660653058a0a2))
* **wl:** deliver IME text via text-input-v3 with XKB fallback ([5c9323a](https://github.com/hugoocoto/n2t/commit/5c9323a945b5ea38ee50bee86c7bdc003a48f649))


### Performance Improvements

* **bridge,android:** cut typing latency with immediate writes, input yield, render worker, and deadlines ([5d7b17a](https://github.com/hugoocoto/n2t/commit/5d7b17abc71e1c60d7771672e9949c7fddb04763))
* **gui:** defer terminal row decode, batch glyphs in atlas, and reduce idle wakeups ([9f1d6ff](https://github.com/hugoocoto/n2t/commit/9f1d6ff2747ca3bead3cf26b432612491c35e084))
* **gui:** retain painted frames and recover from SDL renderer resets ([b192797](https://github.com/hugoocoto/n2t/commit/b1927977eecc5dd345e99ba9d7c0f9efb1f899e3))
* **gui:** retain terminal texture with row damage, background skip, and scroll reuse ([462f885](https://github.com/hugoocoto/n2t/commit/462f885ad3564d4d1fe0ed35f228fb111d8e1158))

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

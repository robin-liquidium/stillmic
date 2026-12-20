<p align="center">
  <img src="Resources/StillmicIcon.png" width="144" alt="Stillmic app icon">
</p>

<h1 align="center">Stillmic</h1>

<p align="center">
  <strong>Background noise removal for your Mac's microphone.</strong><br>
  Free, open source, and light enough to leave running. Your audio stays on your Mac.
</p>

<p align="center">
  <a href="https://stillmic.robin.build"><strong>stillmic.robin.build</strong></a>
</p>

<p align="center">
  <a href="https://github.com/robin-liquidium/stillmic/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/robin-liquidium/stillmic?style=flat-square"></a>
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-blue?style=flat-square"></a>
  <img alt="macOS 15 or later on Apple Silicon" src="https://img.shields.io/badge/macOS-15%2B%20Apple%20Silicon-black?style=flat-square&logo=apple">
</p>

Stillmic adds a microphone called **Stillmic** to your Mac. Pick it in Zoom, Meet, Slack or any other app, and they hear your voice with the keyboard, fan and street taken out. It runs the [DeepFilterNet3](https://github.com/Rikorose/DeepFilterNet) model locally, with no account and nothing sent anywhere.

## Why Stillmic?

- **Light:** the model is hand-ported to C with no machine learning framework. See the numbers below.
- **Idle means idle:** the noise engine only runs while an app is using the Stillmic mic. Otherwise it's asleep, measured at 0.0% CPU.
- **Private:** audio is processed on your Mac and never stored or sent. There are no analytics.
- **Simple:** a menu bar icon with on/off and a mic picker.

## Install

1. Download [`Stillmic.dmg`](https://github.com/robin-liquidium/stillmic/releases/latest/download/Stillmic.dmg).
2. Drag Stillmic into Applications and open it.
3. Choose **Install** when Stillmic offers to add its mic, or use **Install Stillmic Mic…** in the menu bar icon. macOS asks for your password, and all audio on your Mac stops for a moment. Reload any browser tabs that go silent.
4. Select **Stillmic** as the microphone in your call app.
5. Allow microphone access when macOS asks.

**Requirements:** macOS 15 or later on Apple Silicon.

Stillmic starts at login by default, because the Stillmic mic is silent while the app isn't running. You can turn that off in the menu.

## How light is it?

Measured on an Apple silicon Mac on battery. The live CPU figures below are percent of one core.

| | Stillmic |
|---|---|
| CPU during a real call | about 6–10% |
| Memory during a real call | about 23 MB |
| Memory when no app is using the mic | about 12 MB |
| CPU when no app is using the mic | 0.0% |
| Latency, mic to app, including the model's 30 ms | about 80 ms |

macOS's own audio service (`coreaudiod`) uses CPU on top of that, about 7–15% in testing.

The engine matches the official DeepFilterNet implementation to within a couple of 16-bit steps under libDF's reference thresholds, checked by `swift test`.

## Privacy and permissions

Stillmic’s only network activity is checking for and downloading Ed25519-signed updates from GitHub via its out-of-process updater.

- **Microphone:** to read your real mic. It's only open while an app is using the Stillmic mic.
- **Administrator password:** only to install, update or remove the virtual mic, which lives in `/Library/Audio/Plug-Ins/HAL`.

## FAQ

### Does it clean up other people's audio on a call?

No. It only cleans your microphone.

### Why does my mic go silent if I quit the app?

The Stillmic mic only carries what the app gives it. Quit the app and it plays silence, never old audio. Select your normal mic if you want to stop using Stillmic.

### Can I use Bluetooth earbuds as the mic?

You can pick them in the menu, but this hasn't been tested much yet. Using a Bluetooth mic usually drops the earbuds into lower-quality call audio, so a built-in or USB mic will generally sound better.

### How do I remove it?

Choose **Uninstall Stillmic Mic…** from the menu, quit, then delete the app.

<!-- release:start -->
### Latest release: 0.3.0

- Cut idle memory roughly in half (from ~23 MB to ~12 MB) by loading the noise-removal model and audio buffers only while a call is active and releasing them when idle.
- Replaced the bundled Sparkle framework with a lightweight, zero-dependency out-of-process Ed25519 updater (smaller app bundle, zero idle wakeups, and no persistent network cache or open SQLite files).
- Replaced SF Symbols status icons with crisp custom vector-drawn template icons to avoid loading system glyph caches.
- Improved first-time setup with a clean drag-to-Applications DMG layout, upfront microphone permission prompt after driver install, and a guard against registering login items from mounted disk images.
<!-- release:end -->

## Build from source

```sh
git clone https://github.com/robin-liquidium/stillmic.git
cd stillmic
swift test
STILLMIC_SIGNING_IDENTITY=- script/build_and_run.sh --build
```

`script/build_and_run.sh` with no flag also replaces and launches `/Applications/Stillmic.app`. Install the virtual mic from the app's menu. Release packaging and notarization are in [RELEASING.md](RELEASING.md).

```
mic -> Core Audio callback -> DeepFilterNet3 (C) -> ring buffer -> Stillmic driver -> your app
```

The website is in `website/`, built with Astro and deployed as a Cloudflare Worker. Use `bun run lint`, `bun run check` and `bun run fmt` there.

## Credits

Stillmic began as a fork of [NoNoise-Mac](https://github.com/ivalsaraj/NoNoise-Mac) by ivalsaraj, which itself grew from [MetalVoice](https://github.com/Ghostkwebb/MetalVoice) by Ghostkwebb. The idea of a menu bar app feeding a virtual mic comes from them, and the driver in `Driver/` is NoNoise-Mac's, renamed. The app and audio path have since been rewritten.

Noise removal is [DeepFilterNet](https://github.com/Rikorose/DeepFilterNet) by Hendrik Schröter, using its official DeepFilterNet3 weights under the MIT license. Full notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Stillmic isn't affiliated with any of these projects.

## License

[MIT](LICENSE)

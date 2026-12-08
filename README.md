# Parsec Direct

An unofficial Parsec-compatible streaming client for Nintendo Switch 2, Supports signing in with Parsec account info and connecting with the official client. The native client handles signaling, input, video and audio on the Switch 2.

## Install and play

On a homebrew-enabled Switch 2, copy the standalone NRO to `sd:/switch/parsec-direct/` and launch it from the homebrew menu. Sign in with your Parsec account and enter a two-factor code if prompted. Your host must be online and grant you access. The client needs a reachable direct UDP path between peers. Relay fallback is unavailable in this version.

Settings include fit and integer scaling, output canvas, fixed bitrate and an adaptive bitrate ceiling. Remember Login defaults to off. Enabling it saves a reusable session token on the SD card. Do NOT share session.txt. For troubleshooting, review and redact addresses and identifiers from `sd:/switch/parsec-direct/video.log` before making an issue.

Make an issue for any bugs or issues if you want me to fix/implement them in future versions. This version is very much the minimum version that works, and I haven't been able to verify that 1440p / integer scaled 720p works because I don't have easy access to the official Windows client for testing.

| While streaming | Action |
| --- | --- |
| Minus + Plus | Leave stream |
| Minus + X | Xbox Guide |
| Minus + Y | Toggle performance overlay |
| Minus + Left / Right | Adjust bitrate or adaptive ceiling |
| Minus + Down | Toggle gradient dithering |
| Click both sticks | Toggle Joy-Con mouse mode when available |

## Build

Install the Switch 2 ounce-devkit, devkitA64 and portlibs recorded in toolchain.txt, Python 3 and Rust with the aarch64-unknown-none target. Set DEVKITPRO if your SDK is outside /opt/devkitpro. Run from the repository root.

```sh
rustup target add --toolchain stable aarch64-unknown-none
rustup run stable cargo test --locked --offline
make switch2 CARGO="rustup run stable cargo"
```

The build writes target/parsec-direct.nro. Cargo uses the dependency sources included in vendor/. See [credits and licenses](CREDITS.md) for the streaming stack and third-party notices. Original application code is released under GPL-3.0-only. Parsec and Nintendo Switch are trademarks of their respective owners. This independent homebrew project has no official affiliation with either company.

## Native dependency sources

The release uses devkitPro Switch portlibs and the ouncebrew SDK. The six version-matched portlib recipes, package revisions, upstream archive hashes and Switch curl patch are in build-sources/. Each upstream.txt identifies the recipe's revision. The SDK component revisions recorded by the installed ounce-devkit are in build-sources/ounce-devkit-pins.txt. Use the corresponding tagged versions of the toolchain and retain its redistribution notices when rebuilding. The linker generates target/parsec-direct.map for inspection.

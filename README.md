# CapillaryNetwork

A native macOS host and Windows remote desktop client for a trusted local network.
Stream your Mac into a Windows window with keyboard, mouse, clipboard and audio support.
No Moonlight, Sunshine, FFmpeg or additional runtime required.

## Use

Download both apps from [Releases](https://github.com/xt9y-org/CapillaryNetwork/releases).

1. Open the macOS app and grant Screen Recording and Accessibility permissions. Restart it if prompted.
2. Open the Windows executable on the same local network.
3. Enter the Mac's IP address and pairing key, then select Connect.
4. Click the remote desktop to control it. Select a saved Mac to reconnect without entering the key again.

The Mac keeps its pairing key in the user’s local Keychain; Windows protects saved profiles with DPAPI.
Resetting the Mac key revokes saved connections. Discovery uses UDP; an authenticated TCP
connection carries the desktop, input and audio.

On Windows, Ctrl+Shift+V sends clipboard text to the Mac; Ctrl+Shift+C retrieves it.
Use the window system menu to disconnect. Compatibility mode is available if GPU presentation fails.
Audio plays on Windows; the host attempts to mute the Mac's output and restore it on disconnect.

## Source

```text
main.blood                 Entry point and session policy
package.blood              Blood toolchain and native linkage
native/
    macos/
        host.m             AppKit, capture, encoding and remote input
        audio.h            Local output mute and restore
    windows/
        client.c           Win32, decoding, presentation and input
        audio.h            PCM playback
        devices.h          Saved Mac profiles
    shared/
        transport.c/.h     Sockets, authentication and encrypted records
        crypto.c           Platform cryptography
        device.h           Discovery and audio protocol constants
        video.h            H.264 and NV12 helpers
tests/                     Portable protocol and video tests
packaging/                 macOS app metadata
.github/workflows/          Automated builds and releases
```

Blood 0.0.25 owns the entry point and configuration. C and Objective-C bridge native platform APIs:
ScreenCaptureKit and VideoToolbox on macOS, Media Foundation and Direct3D 11 on Windows.
The host encodes H.264; the client prefers hardware decoding and falls back to CPU decoding
and Win32 GDI when needed. Audio uses 48 kHz stereo PCM.

## Build

Install [Blood 0.0.25](https://github.com/anomalyco/blood/releases/tag/v0.0.25) and the platform SDK
(Xcode Command Line Tools on macOS; LLVM and Visual Studio C++ Build Tools with Windows SDK on Windows).

```sh
blood test
blood build capillary.main --release -o CapillaryNetwork
```

Use a `.exe` output extension on Windows. The [release workflow](https://github.com/xt9y-org/CapillaryNetwork/actions)
tests, builds, packages and publishes both apps on ordinary pushes to main or version tags.

## Requirements and limitations

- macOS 15+ on Apple Silicon; Windows 10/11 x64. Windows N may need the Media Feature Pack.
- Releases are experimental, ad-hoc signed on macOS and unsigned on Windows. Verify release checksums.
- Default stream: up to 1920 pixels wide, 60 FPS, approximately 20 Mbit/s. RTT in the window title is
  control round-trip time, not input-to-photon latency.
- Protocol v2 uses mutual PSK authentication, AES-256-CBC and HMAC-SHA256. It has not been security audited.
  Use only on a trusted LAN; never expose the host port publicly or share pairing keys.
- TCP and video processing introduce latency. This mirrors the primary Mac display; it is not a virtual display.
- Some output devices cannot be muted automatically. Forced termination may require restoring Mac audio manually.
  Audio routing and input still need physical-device verification.
- Windows diagnostics: `%TEMP%\CapillaryNetwork.log`. Both apps must use compatible protocol versions.

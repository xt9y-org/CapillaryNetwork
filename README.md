# CapillaryNetwork

An experimental native macOS host and Windows remote-display client for a trusted local network. No Moonlight, Sunshine, FFmpeg or runtime language installation.

## Download

The [Releases](https://github.com/xt9y-org/CapillaryNetwork/releases) page receives a pre-release after **both native builds and protocol tests pass**. Every push to main automatically starts the [build workflow](https://github.com/xt9y-org/CapillaryNetwork/actions). No manual compilation is required for end users.

- macOS 15+ Apple Silicon: extract the ZIP and open CapillaryNetwork.app. It is ad-hoc signed, not notarized. macOS may require manually approving the app under Privacy & Security. Only approve builds from this repository whose checksums you verify.
- Windows 10/11 x64: download and launch the EXE. It is not Authenticode-signed. Windows N editions may need Microsoft's Media Feature Pack. A D3D11 video-capable graphics driver is required.

## Connect

1. Place both computers on the same trusted local network, preferably wired. The Windows PC does not need Thunderbolt.
2. Launch the Mac host and grant Screen Recording and Accessibility in System Settings. Restart the host after granting Screen Recording if necessary.
3. Launch the Windows client. It attempts local broadcast discovery. If the IP address is not detected, use the IPv4 address shown on the Mac.
4. Copy the private 64-hex-character pairing key from the Mac to the Windows connection window, and connect. The Mac accepts only one authenticated connection at a time.
5. The client presents the Mac's primary desktop. If native graphics decoding or presentation fails, it attempts CPU decoding and then a Win32 compatibility renderer. The Compatibility mode checkbox bypasses Direct3D. The saved pairing key is encrypted at rest using Windows DPAPI. Windows diagnostics are written to `%TEMP%\CapillaryNetwork.log` (no pairing keys or screen data). Click inside the remote window for keyboard and mouse control. Close the host or client to disconnect. The host stores its randomly generated 256-bit pairing secret in the current Mac user’s local Keychain. It remains unchanged across restarts. Reset pairing key intentionally revokes saved connections. Windows stores authenticated Mac profiles encrypted with user-scoped DPAPI in HKCU and rediscovery matches the public device fingerprint before authenticating. Select a saved Mac to connect; forget it to delete its saved profile.

The client renders its own Windows cursor. The host captures the Mac display without a cursor. Ctrl+Shift+V sends Windows clipboard text to the Mac. Ctrl+Shift+C requests the Mac clipboard into Windows. Windows shortcuts intercepted by the OS (such as Alt+Tab or Win+L) remain local. The keyboard mapping uses common physical keys, not IME/Unicode composition.

## Implementation

- Blood 0.0.25: pinned executable entry point and session policy. Native C/Objective-C adapters implement the platform-specific capture, networking, cryptographic operations and UI; this is not yet a pure Blood codebase.
- macOS: ScreenCaptureKit, native NV12 frames, hardware-required VideoToolbox H.264 low-latency encoder, no frame reordering. Capture is skipped before encoding while an encoder operation is in flight.
- Windows: Win32 window, the inbox Media Foundation H.264 decoder with D3D11 device-manager acceleration requested; NV12 surfaces go directly through the D3D11 video processor, with a CPU-buffer upload fallback and a software-decoded Win32 GDI compatibility renderer. DXGI flip-discard swapchain, maximum presentation queue depth one.
- Transport: versioned, bounded records, mutual PSK challenge-response, separate per-direction encryption and authentication keys, OS AES-256-CBC and HMAC-SHA256 with authentication before decryption, random IVs and ordered sequence numbers. TCP_NODELAY and bounded writes. No stream playback buffer. This custom protocol has not received a security audit. Never expose the host port publicly or share the pairing key. Discovery alone does not grant access.
- Metrics: client caption reports authenticated control round-trip time, **not input-to-photon latency**.

## Limitations

This is an experimental first pass. Hardware-specific compilation and runtime behavior must be confirmed by CI and testing on real machines. No measured latency claims. TCP can suffer head-of-line blocking, and capture/encode/display refresh add latency. Current default: up to 1920 pixels wide, 60 FPS and ~20 Mbit/s H.264; aspect ratio preserved. Text is lossy 4:2:0 video, not a lossless tile stream. Audio uses 48 kHz stereo PCM over the encrypted connection with bounded Windows playback buffers. When Windows audio is ready and the first audio sample is sent, the host attempts to mute the current Mac output device and restores it on normal disconnect/quit. Devices without a writable mute or volume control keep local playback. A forced termination may require manually restoring sound. No virtual display, resizing of the Mac's actual display, separate Mac app windows, or instantaneous clipboard synchronization. Local cursor does not eliminate application response latency. Automatic discovery can fail across VLANs, guest networks or firewalls.

## Build from source

Install the pinned [Blood compiler](https://github.com/anomalyco/blood/releases/tag/v0.0.25) and platform SDKs. macOS requires Xcode Command Line Tools; Windows requires LLVM and Visual Studio C++ Build Tools with Windows SDK. Run `blood test` and `blood build capillary.main --release -o CapillaryNetwork` (use a .exe extension on Windows). The GitHub workflow packages the macOS binary into an app bundle.

Portable protocol tests (Linux test adapter only, requires OpenSSL development headers):

```sh
cc -std=c17 -Wall -Wextra -Werror -pthread tests/transport_test.c native/transport.c native/crypto.c -lcrypto -o transport-test
./transport-test
```


Protocol v2 requires updating both apps. The first launch of the new Mac host creates a persistent pairing key; pair once using that key. macOS Accessibility and Screen Recording permissions may need to be granted again after updating the ad-hoc-signed host. The audio routing and mouse path require testing on physical machines.

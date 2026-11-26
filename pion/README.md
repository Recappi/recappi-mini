# Recappi Mini — Pion + Invar Cross-Platform Desktop (`pion/`)

Shared **Pion + Invar** cross-platform desktop client for Recappi Mini (macOS arm64 Metal + Windows x64 D3D11).

## Phase 1 Scope (`v0.2.0`)

- **Shared Business Core (`src/`)**
  - `models.pion`: Recappi Cloud REST/SSE/WS data models & parsers (`CloudRecordingPage`, `TranscriptDetail` with seconds→ms normalization & `summaryInsights`, `AskMessage` + citations, `BillingInfo`, Realtime WS caption reducer).
  - `local_store.pion`: Local recording catalog (`desktop-session.json` + 48kHz PCM16 `audio.wav` + interrupted session recovery).
  - `cloud.pion`: Full Recappi Cloud client (`https://recordmeet.ing` or `RECAPPI_ORIGIN`): Device Login authorization + polling, bearer token renewal, billing quota, library sync, resumable multipart slice upload + transcription job polling, Ask AI live SSE streaming, Realtime Live Captions WS claim.
  - `library.pion`, `pill.pion`, `caption.pion`: Unified Invar Liquid Glass UI (`SplitShell` + `PageShell`, search, 64-bar interactive waveform playback scrubber, Summary / Transcript / Ask AI / Account & Settings views, non-activating Floating Pill with Idle/Recording/Uploading/Done states, bilingual Live Caption floating overlay).
- **Thin Native OS Services (`native/`)**
  - macOS (`platform_mac.m`, `audio_mac.m`, `net_mac.m`, `playback_mac.m`): NSStatusItem menu bar, CoreAudio Process Tap + AVAudioEngine 48kHz WAV writer + 24kHz WS streamer, `NSURLSession` HTTPS/SSE/slice-PUT/WebSocket, `AVAudioPlayer` + 64-bar peak extractor, Keychain secret storage.
  - Windows (`platform_win.c`, `audio_win.cpp`, `net_win.cpp`, `playback_win.cpp`): System tray + topmost `WS_EX_NOACTIVATE` + `WDA_EXCLUDEFROMCAPTURE` overlays, WASAPI Loopback + Capture 48kHz WAV writer + 24kHz WS streamer, `WinHTTP` HTTPS/SSE/slice-PUT/WebSocket, Media Foundation decoder + `waveOut` playback + 64-bar peak extractor, DPAPI secret storage.

## Verification Commands

- Unit tests & Apple UI audit: `pionc2 test .` (macOS) / `scripts/build-win.ps1 -Test` (Windows)
- Real HTTPS TLS probe: `./out/Release/recappi-poc --probe-cloud`
- Real WAV + playback peak smoke: `./out/Release/recappi-poc --smoke-wav-play /tmp`
- Real WASAPI / CoreAudio capture smoke: `./out/Release/recappi-poc --smoke-audio both`
- GPU screenshots: `--snap-gpu <dir> mac` (macOS Metal 2x) / `RECAPPI_TEST_CLOAKED=1 ... --snap-live <dir>` (Windows D3D11)

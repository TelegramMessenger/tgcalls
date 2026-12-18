# CLAUDE.md

This is a testbench repository for the tgcalls VoIP library (from Telegram). It contains the full Telegram iOS source tree as a build dependency, but the focus is on testing and debugging tgcalls.

## Build

Requires Bazel 8.4.2 (download to `build-input/` if not present):

```bash
# One-time setup: create build configuration stub
mkdir -p build-input/configuration-repository/provisioning
# Then populate MODULE.bazel, BUILD, variables.bzl, provisioning/BUILD
# (see build-input/configuration-repository/ for existing stubs)

# Build the CLI test tool
./build-input/bazel-9.2.0-darwin-arm64 build //submodules/TgVoipWebrtc/tgcalls/tools/cli:tgcalls_cli
```

Use the pinned Bazel from `build-input/`, never a system-installed one: the version is pinned in the
superproject's `versions.json` (`9.2.0` since 2026-09-14, `8.4.2` before that) and `Make.py` downloads it
and verifies its SHA256. The binary name carries both version and arch.

## Linux Build

Prerequisites (Ubuntu 24.04):
```bash
apt install gcc g++ clang-18 libc++-18-dev libc++abi-18-dev cmake meson ninja-build nasm make autoconf automake \
  libtool pkg-config zlib1g-dev libbz2-dev
```

Download the Linux Bazel binary to `build-input/` (the version `versions.json` pins):
```bash
curl -fL "https://github.com/bazelbuild/bazel/releases/download/9.2.0/bazel-9.2.0-linux-arm64" -o build-input/bazel-9.2.0-linux
echo "049dd21f40ad979db11c3ee68c96a42ce75f1185e69ac61ab20de1501427a410  build-input/bazel-9.2.0-linux" | sha256sum -c -
chmod +x build-input/bazel-9.2.0-linux
```

Build the CLI test tool with clang and libc++:
```bash
export CC=clang-18 CXX=clang++-18 BAZEL_CXXOPTS=-std=c++17:-stdlib=libc++ BAZEL_LINKLIBS=-lc++:-lc++abi:-lm
./build-input/bazel-9.2.0-linux build //submodules/TgVoipWebrtc/tgcalls/tools/cli:tgcalls_cli
```

- **libc++, not libstdc++.** WebRTC is built upstream with clang and libc++ only, and M159 does not compile against
  libstdc++: 13 cannot compare a `pair<string, bool>` with a `pair<string_view, bool>` (`uri_to_id_.find(std::pair{uri,
  encrypt})`, `call/payload_type_picker.cc`), and 14 has no global `isfinite` from `<cmath>`
  (`modules/audio_processing/echo_detector/`). Upstream's main branch is the same, so the next bump will bring more:
  keep the toolchain, don't patch the fork for it.
- `BAZEL_CXXOPTS` and `BAZEL_LINKLIBS` put Bazel's autodetected C++ toolchain on libc++ (the binary links
  `libc++.so.1`). `.bazelrc` passes `CC`/`CXX` to actions, so the genrules' cmake/meson/configure builds (C only) use
  clang too.
- On a machine with less than about 1.5 GB of memory per core, cap `--jobs`. A compile of WebRTC's media files takes
  about a gigabyte, and a job per core thrashed an 8 GB VM: files of a minute took 15-18.
- GNU ld reads static archives once, in order, so a library must come before the ones it calls (`ffmpeg_lib` in
  `submodules/ffmpeg/BUILD` lists libavutil last); Apple's linker never shows a wrong order.
- **The CLI's audio device reports echo cancellation, AGC and noise suppression as built in**, on Linux and macOS
  (`cliAudioDeviceOptions()` in `tools/cli/cli_audio_device.h`, `FakeAudioDeviceModule::Options::
  reports_builtin_processing`), so WebRTC's voice engine runs without its software ones, as in the app (its shared call
  audio device reports all three built in, and its `WEBRTC_IOS` build keeps echo cancellation and AGC off). Both host
  builds of WebRTC (neither defines `WEBRTC_IOS`) would turn them on, and noise suppression at `kHigh` removes the
  CLI's steady tones: the audio checks fail (11.0.0 heard 0-300 frames a side instead of about 650; M123 the same). A
  healthy log (`--log-file`) has at least three `Disabling EC|AGC|NS since built-in … will be used instead` lines per
  participant (more for a custom engine's channels) and no `AEC3 created`. A custom engine's explicit noise
  suppression request goes to the "built-in" one there, as in the app.
- **Linux arm64 only.** `MODULE.bazel` pins wasi-sdk (the compiler of the 19.0.0 wasm core the CLI embeds) for arm64
  Linux alone, so on an x86_64 host the wasm genrules would fail; the Dockerfile stops there with that reason.

## Docker Build

Build a minimal Linux container image from macOS (or any Docker host). The build context is the whole superproject:

```bash
# Build, from the superproject's root (BuildKit cache: first build ~25 min on an 8 GB Docker VM, rebuilds seconds)
docker build -t tgcalls-test -f submodules/TgVoipWebrtc/tgcalls/Dockerfile .

# Run locally
docker run --rm tgcalls-test --mode p2p --duration 5 --quiet
docker run --rm tgcalls-test --mode reflector --reflector 91.108.13.2:598 --duration 10 --quiet

# Push to ECR for AWS deployment
docker tag tgcalls-test 654654616143.dkr.ecr.eu-west-1.amazonaws.com/tgcalls-test:latest
docker push 654654616143.dkr.ecr.eu-west-1.amazonaws.com/tgcalls-test:latest
```

The Dockerfile uses a multi-stage build. Stage 1 is the full build environment of "Linux Build" above: the pinned Bazel,
checked against its sha256, and one compile job per 1.5 GB of the VM's memory. Stage 2 is a minimal runtime image:
Ubuntu with `libc++1-18` and `libc++abi1-18`. Bazel's build cache is preserved across `docker build` invocations via
`--mount=type=cache` (`docker builder prune` empties it: the next build compiles everything again). The image takes the
Docker host's architecture and builds on arm64 only (Apple Silicon, Fargate ARM; see "Linux Build").
`Dockerfile.dockerignore` (beside the Dockerfile; BuildKit reads it in place of a root `.dockerignore`) keeps
`build-input/` (the app's configuration with its API credentials and provisioning profiles, the codesigning checkout),
git metadata, `bazel-*` and the agents' scratch directories out of the context, and the Dockerfile writes the empty
`build_configuration` module that `MODULE.bazel` names, so any checkout builds the image, with or without `Make.py`
having run.

## Testing

### Local Mass Testing

Run large-scale P2P tests locally using `run-local-test.sh`. Launches N parallel processes, each running a single call, and aggregates results.

```bash
# 1000 calls, 150 parallel, 30% loss (default settings)
./submodules/TgVoipWebrtc/tgcalls/tools/cli/run-local-test.sh -n 1000

# Custom parallelism and duration
./submodules/TgVoipWebrtc/tgcalls/tools/cli/run-local-test.sh -n 500 -j 100 -d 30

# Custom loss parameters
./submodules/TgVoipWebrtc/tgcalls/tools/cli/run-local-test.sh -n 1000 --drop-rate 0.5 --delay 100-300
```

Options: `-n NUM` (count), `-j PARALLEL` (default 150), `-d DURATION` (default 15s), `--drop-rate RATE` (default 0.3), `--delay MIN-MAX` (default 50-200), `--mode MODE` (default p2p), `--version VER` (default 13.0.0).

Typical results: 100% success rate at 30% loss on Apple Silicon (16 cores).

### AWS Mass Testing

Run large-scale reflector tests on ECS Fargate (ARM64). Infrastructure is pre-configured in eu-west-1. Requires Docker push first.

```bash
# Launch 1000 tasks across all Telegram reflectors, 30s each
./submodules/TgVoipWebrtc/tgcalls/tools/cli/run-test.sh -n 1000 -d 30

# Collect results
./submodules/TgVoipWebrtc/tgcalls/tools/cli/run-test.sh --results
```

The script fetches the reflector list from `https://core.telegram.org/getReflectorList`, embeds the IPs as a `--reflector-list` argument (each task picks a random IP + random port 596-599), and launches in waves of 500 (Fargate concurrent task limit). Results are collected from CloudWatch Logs with automatic retry for delayed log delivery.

**AWS resources** (eu-west-1, account 654654616143):
- ECR: `tgcalls-test`
- ECS cluster: `tgcalls-test`
- Task definition: `tgcalls-test` (ARM64 Fargate, 0.25 vCPU, 512MB)
- CloudWatch log group: `/ecs/tgcalls-test`
- Subnets: `subnet-0292f49f3b4885428`, `subnet-09b8edab6eb20b837`, `subnet-0f464b5c62c9a6d1a`
- Security group: `sg-0d87a1f19be76c160`

**Cost**: ~$0.01 per 100 tasks (~$0.10 per 1000-task run).

## tgcalls CLI Test Tool

Located at `submodules/TgVoipWebrtc/tgcalls/tools/cli/`. Runs tgcalls instances in-process with emulated signaling and validates audio/media flow.

```bash
# P2P mode (direct loopback, no network)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode p2p --duration 10

# Reflector mode (routes through a real Telegram UDP reflector)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode reflector --reflector 91.108.13.2:596 --duration 10

# Random reflector from a list (picks one at random, randomizes port 596-599 if no port given)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --reflector-list "91.108.13.2,91.108.13.3,91.108.9.1" --duration 10

# Simulate lossy signaling (30% drop, 50-200ms random delay)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode p2p --duration 30 --drop-rate 0.3 --delay 50-200

# Quiet mode (summary only, full tgcalls logs dumped on failure)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode p2p --duration 5 --quiet

# Group mode (in-process SFU with N participants)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 3 --duration 10

# Mixed group mode (CustomImpl + ReferenceImpl participants)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 2 --reference-participants 2 --duration 15

# Group mode with video (H264 simulcast, pattern generator)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 2 --video --duration 15

# Mixed group with video (both CustomImpl and ReferenceImpl send/receive video)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 2 --reference-participants 2 --video --duration 15

# ReferenceImpl-only video
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 0 --reference-participants 3 --video --duration 15

# Video requested in the real app's order (before the join response / data channel) — the
# regression test for ReferenceImpl's "incoming video never arrives in real group calls" bug
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 0 --reference-participants 2 --video --early-video-request --duration 15

# Incoming video sinks replaced while frames flow (what a quality switch does in the app) — the
# regression test for the ReferenceImpl dangling-sink crash in rtc::VideoBroadcaster::OnFrame
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 1 --reference-participants 1 --video --video-sink-churn --duration 8

# Every video request dropped and issued again on the same PeerConnection, five times, under a
# 150 ms downlink delay (what leaving and re-entering the video grid does in the app) — the
# regression test for ReferenceImpl's "one tile stays frozen after the grid comes back" bug (a
# default receive stream created from an in-flight packet kept the SSRC's demuxer binding). Needs
# six participants to hit the window reliably on a host; must give "0/30 stalled".
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 0 --reference-participants 6 --video --video-rerequest --duration 6

# Outgoing video handed over the way the iOS wrapper does it — as a VideoCaptureInterface, at join
# (descriptor.videoCapture) or after it (setVideoCapture) — the regression test for ReferenceImpl's
# "camera on, server says video, nothing ever sent" bug. Both must give 2/2.
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 0 --reference-participants 2 --video --video-via-capture --duration 12
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 0 --reference-participants 2 --video --video-via-capture-late --duration 12

# The app's requested list includes the participant's own endpoint; the engine must drop it before
# the SFU sees it and serve the own-endpoint sink from the camera preview. Must give
# "Self video requests: 0" and "Own preview missing: 0".
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 1 --reference-participants 1 --video --video-via-capture --request-own-video --duration 12

# Group mode with end-to-end encryption (mixed engines)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group --participants 1 --reference-participants 1 --video --duration 25 --e2e

# Group churn stress test (100 join/leave cycles, then validate base group)
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group-churn --participants 3 --duration 10

# Group churn with video
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group-churn --participants 3 --video --churn-cycles 100 --duration 10

# Mixed implementations churn
./bazel-bin/submodules/TgVoipWebrtc/tgcalls/tools/cli/tgcalls_cli --mode group-churn --participants 2 --reference-participants 1 --video --duration 10
```

`--mode` is required (`p2p`, `reflector`, `group` or `group-churn`) unless `--reflector-list` is used (implies reflector mode). Exit code 0 = success. Exit code 1 = failure.

For p2p/reflector: success = call established, stats logs non-empty, BWE non-zero for both sides.
For group (audio): success = all N participants report `isConnected = true` AND all participants receive remote audio (non-zero SSRC with level > 0.05 via `audioLevelsUpdated`). Remote 440Hz sine tone typically arrives at ~0.126 level.
For group (video): audio criteria plus every participant receives ≥1 decoded video frame from every other participant via `FakeVideoSink` frame counting.
For group-churn: success = all churn cycles complete without crash/hang AND base group passes group validation (all connected, all receiving audio, and if video, all receiving video from all other base participants).

### CLI Options
- `--mode p2p|reflector|group|group-churn` — call mode (required unless `--reflector-list` used)
- `--reflector host:port` — single reflector address
- `--reflector-list addr,addr,...` — comma-separated list, one picked at random
- `--version VER` — caller tgcalls protocol version (default: `13.0.0`)
- `--version2 VER` — callee tgcalls protocol version (default: same as `--version`). Enables cross-version interop testing.
  Either may be `compat:<version>` (2026-10-27): `InstanceV2CompatImpl` constructed under that call
  version, which the version registry cannot give (it maps 7.0.0–13.0.0 to `InstanceV2Impl`), so
  `--version compat:8.0.0 --version2 8.0.0` is CompatImpl against an unchanged 8.0.0 peer.
- `--wasm-core PATH` — CLI-only override: run the caller's pump core from a module file instead of the version-derived default (`NONE` forces native). Mainly for variant modules; version `19.0.0` already uses the module embedded in the binary. Exists only because the CLI target defines `TGCALLS_ALLOW_EXTERNAL_WASM_CORE` — the app has no such loader.
- `--wasm-core2 PATH` — same for the callee (defaults to `--wasm-core`; `NONE` forces native)
- `--custom-params JSON` — sets the caller's engine `customParameters` as a JSON object (merged
  with the `wasm_core_path` entry the CLI synthesises from `--wasm-core`). This is how to
  exercise the default-off flags without a server-side rollout: e.g.
  `network_disable_stun_when_unconfigured`,
  `network_reference_immediate_capture_renegotiation` (and the default-ON ones as `false` to
  compare against the old behaviour: `network_reference_use_addtrack`, ON since 2026-10-12, the old
  two-round shape; `network_reflector_resolve_remote_candidate_ip`, ON since 2026-10-27, the
  reflector keying defect).
- `--custom-params2 JSON` — same for the callee. Independent of `--custom-params` — unlike
  `--wasm-core2` there is no fallback to the caller's value — so `--custom-params2` **alone**
  gives the callee different engine parameters than the caller, enabling a within-call A/B on
  one flag. See `--log-file` below to capture evidence of what a flag actually did:
  `SetLogToStderr(false)` is set unconditionally by the engines and no file sink exists without
  it, and `RTC_LOG` is process-global, so one `--log-file` captures both endpoints' output
  interleaved.
- `--participants N` — number of CustomImpl participants in group mode (default: 3)
- `--reference-participants N` — number of ReferenceImpl (PeerConnection-based) participants in group mode (default: 0). Total = `--participants` + `--reference-participants`.
- `--duration N` — test duration in seconds (default: 10)
- `--drop-rate 0.0-1.0` — signaling packet drop probability
- `--delay min-max` — signaling delay range in ms (e.g., `50-200`)
- `--video` — enable H264 video with simulcast in group mode (both CustomImpl and ReferenceImpl participants)
- `--video-late` — p2p/reflector: both sides get a camera mid-call through `setVideoCapture` (callee at
  3 s, caller at 5 s) instead of at construction, so each side must offer its new channel
  mid-call. With `--video` or `--video-late` the summary prints `Video frames: caller received N,
  callee received M` (a `FakeVideoSink` on each side); every p2p run prints `Remote media state:
  caller=N callee=M updates`. Neither is a pass criterion (exit code is unchanged); read them, since
  "exit 0" never proved two-way media. Added 2026-10-11 for the 14.0.0 rewrite.
- `--video-screencast` — p2p/reflector, with `--video`, `--video-late` or `--video-late-*-ms`: both
  sides' captures are created as screen captures (`isScreenCapture`, what the iOS screencast
  capturer is). Every private-call engine must then show `Video frames` both ways: 7/8/9/12/13 on
  their separate screencast channel, 10/11, 14 and 18/19 on the camera's transceiver with the
  screencast encoding (`group/ScreencastSendParameters.h`: `target_bps: 2000000` in the encoder
  stats where the camera reads 1228800). The screen is encoded as video, at the frame size handed over
  (the iOS app brings it to at most 1 Mpx; the CLI's 1280x720 stays): `content_type: kRealtimeVideo`
  for every version, 13.0.0 included. Those changes are iOS-only (`kIosPrivateCallScreencast`);
  the CLI builds them through `TGCALLS_ALLOW_TEST_KNOBS`, so the check exercises them on the host.
- `--video-screen-callee-ms N` — p2p/reflector: N ms after start the callee's capture is replaced by a
  screen capture (`setVideoCapture` with a second capture, `isScreenCapture`): a camera switched to a
  screen share mid-call; alone, a screen share that starts mid-call. With the callee's own camera
  (`--video` or `--video-late-callee-ms`) it reuses that transceiver, which is how 14.0.0's re-apply of
  the video encoding after a glare rollback is reproduced (`submodules/TgVoipWebrtc/CLAUDE.md`,
  InstanceV2CompatImpl).
- `--av1-power-off-ms` / `--av1-power-on-ms` `caller|callee:MS` — p2p/reflector: that side's power state pauses (or
  allows again) sending AV1 MS after the instances are created (`Instance::setVideoSendAv1AllowedByPower`), on the
  camera schedule; repeatable. Writes `tgcalls_cli: AV1 paused|allowed by power on the <side>` into the `--log-file`.
  `run-av1-tests.sh` uses it (see "AV1 in InstanceV2ReferenceImpl").
- `--video-codec-override caller|callee:MS:CODEC` (`auto` clears it) / `--video-max-bitrate caller|callee:MS:KBPS`
  (0: the default) / `--video-max-resolution caller|callee:MS:LINES` (360 for 360p; 0: the source's own size) —
  p2p/reflector: that side's debug controls MS after the instances are created (`Instance::setVideoSendCodecOverride`
  / `setVideoSendMaxBitrateKbps` / `setVideoSendMaxResolution`), on the camera schedule; repeatable, kept in
  command-line order at equal times. Writes `tgcalls_cli: video codec override|video max bitrate|video max resolution
  on the <side>: …`.
- `--video-sink-churn` — with `--video`, once frames flow each participant replaces every incoming video sink five times, one second apart (`addIncomingVideoOutput` with a fresh sink, old sink released) — what the app does on a quality switch, where the tile's view owns the sink. An engine that keeps a raw pointer to a dead sink segfaults in `rtc::VideoBroadcaster::OnFrame`; validation then counts frames on the NEW sinks only. Known limitation: in mixed groups the pairs receiving from a ReferenceImpl SENDER fail this (0 frames after the last replacement) because the host reference sender throttles to ~1–3 fps after the first seconds regardless of sinks (41–65 frames in 30 s vs ~750 from CustomImpl senders; `_minOutgoingVideoBitrateKbit` is never applied there) — use it with reference-only or CustomImpl-only groups, or with reference RECEIVERS of CustomImpl senders.
- `--video-rerequest` — with `--video`, once frames flow each participant's SFU downlink gets a
  150 ms delay, then five rounds of `setRequestedVideoChannels({})` followed a second later by the
  full accumulated set again, on the same PeerConnection, sinks kept throughout. Validation adds
  `Video after re-request: X/Y stalled (must be 0)`: every sink must receive frames past the count
  recorded just before the re-request. The regression test for ReferenceImpl's frozen tile after
  the video grid comes back; needs `--reference-participants 6` to hit the window on a host.
- `--screencast-participants I,J,...` — group mode, with `--video`: those participants share a screen instead of a
  camera, as the app's in-app ScreenCaptureKit share does (`VideoContentType::Screencast`, `iosInAppScreencast`, no
  microphone, a 60 fps 1280x720 source, a 440 Hz tone as screen audio through `addExternalAudioSamples` every 10 ms; no
  `createAudioDeviceModule`, so the engine records from its external audio buffer). A sharer is a sender only in the
  audio checks: every other peer must hear its screen audio, and it need not hear or report anyone (the app's share
  connection plays no audio, and the app reads levels from the main connection only; the reference engine's levels
  come from playout). Every group run with `--video`
  prints `Wire: P<id>[ (screen)] layer <L> pt <PT>: N packets, N frames, F fps` per sender, layer and payload type
  (`GoSfu_QueryPayloadTypeStats`): which codec each layer carried.
- `--sfu-av1` — the SFU's join responses list AV1 106 (RTX 107) (`GoSfu_SetListAv1`). `--av1-screencast` sets
  `allowAv1ScreencastSending` on every participant (Debug Settings "Group calls: AV1 screen sharing");
  `--av1-screencast-layers single|top|every` sets `av1ScreencastLayers` (default every, as in the app);
  `--sfu-dd-id ID` makes the SFU's join responses list the AV1 Dependency Descriptor at ID
  (`GoSfu_SetDependencyDescriptorId`), and every group run with `--video` also prints `Wire: P<id>[ (screen)] layer <L>
  pt <PT> dependency descriptor: N packets`, the packets carrying it at that ID (else 11);
  `--av1-test-encoder-fails` makes the sharers' AV1 encoder fail to initialise. `run-group-av1-tests.sh` (see "AV1 in
  group calls") drives them.
- `--video-quality-switch MS` — group mode: 3 s after the start, then every MS, every receiver's request for the
  screen-sharing participants alternates between thumbnail and full (their low and their top layer: with AV1 on the top
  layer, a decoder switch between H264 and AV1 on one receive stream). Validation adds `Video after quality switch: X/Y
  stalled (must be 0)`: every sink must get frames in every interval.
- `--sharer-ingress-loss RATE` — group mode: packets from the screen-sharing participants are dropped on the way into the
  SFU at this rate.
- `--video-quality thumbnail|medium|full` — with `--video`, every participant requests video with
  this `maxQuality` and `minQuality` Thumbnail, the shape the app sends (without the flag the harness
  requests Full/Full, which never exercised the lower qualities). The Go SFU refuses a `maxHeight`
  below its lowest layer (180), so an engine that maps a quality off the protocol's 180/360/720 scale
  gets no video. The regression test for ReferenceImpl's thumbnail constraints (it sent `maxHeight 90`;
  see the ReferenceImpl notes in `submodules/TgVoipWebrtc/CLAUDE.md`):
  `--participants 0 --reference-participants 2 --video --video-quality thumbnail` must give 2/2.
- `--builtin-codec-order` — expose the raw builtin WebRTC video factory order to PeerConnection instead of the default iOS-shaped order (two H264 entries, VP8, VP9 profile 0) the fake platform advertises. PeerConnection numbers dynamic payload types by walking that list, so the order decides what lands on PT 104; the builtin host order happens to put an H264 profile there and masked the ReferenceImpl receive-table bug (see the ReferenceImpl notes in `submodules/TgVoipWebrtc/CLAUDE.md`). Use it only to compare against the old behaviour.
- `--early-video-request` — with `--video`, each joining participant calls `setRequestedVideoChannels` for every already-joined participant right after `emitJoinPayload`, i.e. before the join response is applied and before the data channel opens. That is the real app's call order (`PresentationGroupCall` requests video for known participants immediately after the context issues `emitJoinPayload`); the stock harness only requests video once the SFU announces `ActiveVideoSsrcs`, which arrives ~500 ms after the data channel opens and never exercised that path. Group mode only.
- `--video-via-capture` / `--video-via-capture-late` — with `--video`, participants hand their outgoing video to the engine as a `VideoCaptureInterface` (built by the fake platform's `FakeVideoCapturer`, tinted by participant id) instead of the CLI-only `descriptor.getVideoSource` shortcut: `--video-via-capture` sets `descriptor.videoCapture` at construction (the iOS wrapper's join-time path, camera already on), `--video-via-capture-late` calls `setVideoCapture()` right after the join response (the wrapper's `requestVideo:` path, camera switched on mid-call). This is the only way the harness exercises the contract the app actually uses; `GroupInstanceReferenceImpl::setVideoCapture` was an empty stub until 2026-09-06 and every `getVideoSource` run passed regardless. Group mode only.
- `--request-own-video` — with `--video`, every participant's requested-video set also contains its OWN endpoint (and a sink is registered for it), which is what the app hands the engine (its roster includes the local participant; the local tile asks like any other). The SFU never lists the receiver in `ActiveVideoSsrcs`, so the harness appends it itself. Validation then asks the SFU (`GoSfu_QueryRequestedLayer(receiver, receiver)`) whether any participant requested itself — must be 0 — and, when combined with a `--video-via-capture*` feed, requires the own-endpoint sink to have received camera-preview frames ("Own preview missing" must be 0). Group mode only.
- `--e2e` — group mode only: install a reversible per-participant keyed transform as
  `descriptor.e2eEncryptDecrypt`, so the run exercises the real encrypted frame path (the two-byte
  Opus trailer, the H264/VP8 plaintext prefixes, the validation retry). The key is derived from the
  participant's user id, so an engine that resolves the wrong `userId` fails the tag check instead
  of silently passing; the nonce is random per call so the four-attempt retry is exercised.
  Deliberately does NOT set `descriptor.isConference` — that flag is unrelated to encryption and
  drops CustomImpl's outgoing video to one simulcast layer.
  **The pass counters do not prove decryption.** Ciphertext fed to Opus still produces a level, and
  the error-resilient H264 decoder emits corrupt frames rather than refusing. Judge decryption by
  the level *value* (a real 440 Hz sine reads a steady ~0.126–0.133; garbage swings 0.157–1.000),
  and confirm the harness can fail by keying decrypt on the wrong id — that must give 0/2.
- `--mute-participants I,J,...` — group mode: the participants with these indexes (0-based over
  custom then reference) join muted and stay muted unless `--unmute-after` fires. Validation then
  relaxes "everyone receives audio" to the unmuted participants, requires no peer to report a muted
  SSRC above level 0.05, and adds a `Muted audio leaks: X/Y (must be 0)` line: the SFU counts the
  audio RTP packets it receives per SSRC (`GoSfu_QuerySsrcPackets`, read just before teardown) and
  every participant that stayed muted must have sent **none**. The level check alone cannot see the
  difference between silence and no stream — `GroupInstanceReferenceImpl` used to mute by disabling
  the track only, which zeroes samples but keeps encoding, and a muted reference participant sent
  456 packets in a 10 s run at level 0.000 (fixed 2026-09-15; see the ReferenceImpl notes in
  `submodules/TgVoipWebrtc/CLAUDE.md`). Use ≥3 participants: with only one unmuted participant the
  "unmuted participants receive audio" rule fails because it has nobody to hear.
- `--unmute-after N` — group mode, with `--mute-participants`: run for N seconds, then unmute those
  participants mid-call. **Nothing is signalled to the peers** — they must notice the new SSRC from
  the media alone, as in a real call. This is the regression test for "a participant who unmutes after
  a while is never heard" on `GroupInstanceReferenceImpl`: the unmute deliberately lands *after* the
  peers have renegotiated for the SSRCs they saw at join, which is when the original design's
  unsignaled catch-all on mid=0 stopped receiving (see the ReferenceImpl notes in
  `submodules/TgVoipWebrtc/CLAUDE.md`; since 2026-09-19 mid=0 is sendonly and every SSRC is found
  from the packets the demuxer drops). Validation adds a `Late unmute heard: X/Y` line requiring
  every peer to report a real level for the late SSRC. Use ≥3 participants so a first renegotiation
  actually happens: `--participants 2 --reference-participants 1 --mute-participants 1 --unmute-after 8
  --duration 20` scored 1/2 before the fix and 2/2 after. Two controls make the result meaningful:
  the all-custom group (`--participants 3 --mute-participants 1 --unmute-after 8`) passes either way,
  and the same late unmute with NO prior renegotiation
  (`--participants 1 --reference-participants 1 --mute-participants 0 --unmute-after 8`) also passes
  either way — which is what pins the cause to the renegotiation rather than to the lateness.
- `--peer-volume I:V[:MS]` — group mode, repeatable: participant I sets every other participant's audio SSRC to volume
  V (`GroupInstanceInterface::setVolume`, the app's per-participant volume, 0–10; the app's range is about 0–2) MS ms
  after everyone connected, or with no MS (0) right after the participants are created, before any engine knows those
  SSRCs (the app sets volumes from the participant list). Each participant's playout is measured (`GroupPlayoutMeter`,
  RMS per 100 ms) and validation prints `Playout volume: P<I> at V from MS ms: RMS … against … at volume 1, ratio R`:
  R must be V within max(0.05, 10% of V). Volume 1 is what I played before its first change when that change is timed,
  else the mean of the participants that changed nothing (so a change at 0 needs one). A timed change needs 3 s of the
  run before and after it; it cannot be combined with `--network-scenario`, `--unmute-after`, `--mute-participants`,
  `--split` or `--video-quality-switch`. Every sender plays the same 440 Hz tone, so use two participants, or a timed
  change, which compares a listener with itself. The reported levels are measured before the volume, so `Audio levels
  heard` stays as it was even at volume 0. The regression test for the reference engine's `setVolume`, a no-op until
  2026-12-09: `--participants 0 --reference-participants 2 --peer-volume 1:0.5:5000 --duration 10` and `--peer-volume
  1:0` read ratio 1.00 before the fix, 0.50 and 0.00 after; the custom engine reads them right either way.
- `--video-min-playout-delay MS` — group mode, with `--video`, `--screencast-participants` and the default video feed
  (not `--video-via-capture*`): every receiver requests the sharers' channels with `VideoChannelDescription::
  minPlayoutDelayMs` MS (the app's debug smooth screen share; cameras keep 0). Each frame of `FakeVideoTrackSource`
  carries its capture time (`tools/cli/video_capture_stamp.h`) and each sink the median capture-to-sink time of the
  frames it read from 2 s after its first; validation prints `Video playout delay: P<receiver> from <sender>[ (screen)]:
  median N ms over K stamped frames` and needs a share at 0.75 × MS or more and a camera below that, with 20 frames
  each. Not MS itself: WebRTC releases a frame for decoding its expected decode time plus a 10 ms render delay before
  its render time, and the sink sees it after decoding. With `--video-rerequest` or `--network-scenario`, which hold
  the downlink back themselves, the cameras' medians are printed unbounded. Measured 2026-12-09 at 300: shares 271–301
  ms on both engines and mixed, cameras 3–55, shares without the delay 5–47; under `--video-rerequest`'s 150 ms
  downlink delay shares ~450 and cameras ~200, and every re-request applies the delay again (the engines' log lines,
  `GroupRef: minimum playout delay 300 ms for endpoint …` / `IncomingVideoChannel: minimum playout delay 300 ms …`).
- `--video-jitter-timing webrtc|measure|steady` — group mode: `GroupInstanceDescriptor::videoJitterTiming` for every
  participant (the app's steady video timing; the reference engine only: `group/SteadyVideoJitterTiming.h`, every
  incoming video's `SteadyVideoTiming #N …` line every 5 s). Pair it with `--video-min-playout-delay 300`, the delay
  the model assumes. Compare it with a `measure` run started at the same moment, since host load moves latency by
  seconds from one run to the next, and read the share's sink lines (`GroupRef: video timing for <sharer>`: frames,
  x2/x3+ gaps, arrival offset jitter). The `Frame scheduled out of order` count alone proves nothing: the steady
  model's render times only grow, so it reads about 0 whatever the model skipped earlier, silently (fast-forward has
  no log line). On 2026-12-11, at load ~1000, two such pairs (`--participants 0 --reference-participants 3 --video
  --screencast-participants 0 --video-min-playout-delay 300 --duration 15`), WebRTC's timing against the steady model:
  - the share at the sinks: 35 / 22 fps against 36 / 22;
  - gaps (x2 + x3+): 111 / 75 against 82 / 51;
  - offset jitter (median window): 327 / 947 ms against 221 / 324;
  - out-of-order drops: 287 / 72 against 0 / 0.

  Frames arrived 300–980 ms (p50) beyond the fastest path there, more than a 300 ms buffer holds, so those runs show
  the wiring, not the smoothness.
- `--mute-participants` / `--unmute-after` in p2p/reflector mode (2026-10-27): index 0 is the
  caller, 1 the callee; the side is muted right after creation and, with `--unmute-after N` (N below
  `--duration`), unmuted at N s, which also writes a `tgcalls_cli: unmuting the muted side(s)` line
  into the `--log-file`. Nothing is validated; read the log: a muted side's `AudioSendStream::Start`
  and `First audio RTP packet sent to pacer` must come after that line. The unmute shares one
  schedule with the camera attachments (`--video-late`, `--video-late-caller-ms` /
  `--video-late-callee-ms`), which is how a glare is made to roll a muted side's first offer back
  (13.0.0 → compat:13.0.0 with `--delay 0-1200`, caller camera swept over 1000–4000 ms). Added for `InstanceV2CompatImpl`'s mute,
  which used to keep the send stream running (see `submodules/TgVoipWebrtc/CLAUDE.md`).
- Every group run also prints `Audio levels heard: X/Y pairs` (every peer must report a real level
  for every unmuted sender — a participant who is audible but never reaches the level reports is
  the "never shown as speaking" defect) and `Unsignaled audio: N stream(s) (must be 0)` (the engine
  log is scanned for `Creating unsignaled receive stream`; the reference engine must receive audio
  only through m-lines that signal the SSRC). Both added 2026-09-19; the unfixed engine scored 6
  unsignaled streams for 3 reference participants.
- `--churn-cycles N` — number of join/leave cycles in group-churn mode (default: 100)
- `--network-scenario NAME` — network simulation test scenario (e.g., `step-down-up`). Group mode only.
- `--split caller|callee` (p2p) / `--split host|join` (group), `--split-socket PATH`, `--participant-id-offset K`
  (group join) — one side of the call per process, so two builds can call each other (`tools/cli/CLAUDE.md`,
  "Split-process calls"; `run-mixed-version-tests.sh` runs the old-build/new-build matrix).
- `--quiet` — summary output only
- `--log-file PATH` — write RTC_LOG output to a file — log sinks are process-global, so one flag captures both sides; needed to observe `[core]` marker lines

### Modes
- **P2P**: Direct loopback, `enableP2P=true`, no servers configured
- **Reflector**: Routes through a Telegram UDP reflector, `enableP2P=false`, configures `RtcServer` with `login="reflector"` and random peer tags (16 bytes, byte 0 = `0x00` for caller, `0x01` for callee)
- **Group**: In-process SFU with N participants using `GroupInstanceCustomImpl` and/or `GroupInstanceReferenceImpl`. The SFU is implemented in Go using Pion's low-level ICE/DTLS/SRTP/SCTP APIs (not PeerConnection), linked into the same process via CGo c-archive. Each participant gets a full ICE + DTLS + SRTP + SCTP transport stack over localhost UDP. Audio RTP is selectively forwarded between all participants. With `--video`, H264 video with 3-layer simulcast is enabled. Mixed-implementation groups (CustomImpl + ReferenceImpl) are supported via `--reference-participants`.
- **Broadcast**: tgcalls no longer plays broadcast (the app-side player replaced it). The broadcast testbench stays: the
  Go SFU's emulated broadcast server (`tools/go_sfu/CLAUDE.md`, "Broadcast server"), the measuring libraries and the
  old engine's recorded baseline, `tools/cli/broadcast-baseline/`, which telegram-ios's `Tests/BroadcastRunner` is held
  to (`tools/cli/CLAUDE.md`, "The broadcast testbench").
- **Group Churn**: Stress test for participant join/leave dynamics. Creates a base group of N participants, then rapidly cycles an additional participant in and out `--churn-cycles` times (default 100). After churn, validates that the base group is healthy: all connected, all receiving audio, and if `--video` is enabled, all receiving video. Alternates between CustomImpl and ReferenceImpl for the cycling participant. The `--duration` controls the stabilization wait after churn completes.

## Project Structure

- `submodules/TgVoipWebrtc/tgcalls/tools/cli/` — CLI test tool (main.cpp, group_mode.cpp, group_participant.h/.cpp, group_churn_mode.h/.cpp, fake_video_source.h/.cpp, fake_video_sink.h, run-test.sh, run-local-test.sh, BUILD)
- `submodules/TgVoipWebrtc/tgcalls/tools/go_sfu/` — Go/Pion SFU library (sfu.go, participant.go, mux.go, go.mod/go.sum), built as c-archive via rules_go + Gazelle, linked into tgcalls_cli
- `submodules/TgVoipWebrtc/tgcalls/tgcalls/` — tgcalls library source
- `submodules/TgVoipWebrtc/tgcalls/tgcalls/group/` — group call implementations (GroupInstanceCustomImpl, GroupInstanceReferenceImpl, GroupNetworkManager, GroupJoinPayloadInternal)
- `submodules/TgVoipWebrtc/tgcalls/tgcalls/v2/` — v2 implementation (InstanceV2Impl, InstanceV2ReferenceImpl, InstanceV2CompatImpl, NativeNetworkingImpl, SignalingSctpConnection, SignalingTranslator)
- `submodules/TgVoipWebrtc/tgcalls/tgcalls/v2wasm/` — pump-boundary call core: `CallCoreABI.h` (C ABI v1, a PeerConnection-projection contract since Phase 2.5; since Phase 2.6 also the raw signaling-packet boundary, N-channel data-channel surface, and audio/ICE config knobs), `ReferenceCallCore` (portable control logic, the parity baseline; since Phase 2.6 owns signaling framing via `SignalingFraming`/`CoreGzip`/`CoreBase64`), `CallCoreHost` (harness — since Phase 2.6 seals/routes core-framed packets rather than parsing signaling JSON itself), `InstanceV2PumpImpl` (**versions `18.0.0` = native core and `19.0.0` = embedded wasm core**, both wire-compatible with stock 11.0.0, for a server-side A/B on the substrate); Phase 2 adds the `reference-core-abi1.wasm` module + WAMR backend; Phase 2.5 adds a second module, `variant-core-abi1.wasm` (`VariantCallCore`, wasm-only), demonstrating behavior changes (SDP munge, adaptive bitrate cap, periodic ICE restart) with no harness/CLI rebuild; Phase 2.6 extends the variant demo with signaling padding, an `exp0` data-channel ping/pong, and APM/config-knob demos; Phase 3 embeds the reference module in the binary, compiles the external-module loader out of the app, and deletes the V1 (wire 10.0.0) framing
- `submodules/TgVoipWebrtc/BUILD` — contains `tgcalls_core` target (C++ only, macOS-native) and `TgVoipWebrtc` target (iOS, ObjC)
- `third-party/webrtc/` — WebRTC source and BUILD
- `third-party/webrtc/webrtc/net/dcsctp/` — dc-sctp (SCTP implementation)
- `third-party/webrtc/webrtc/media/sctp/dcsctp_transport.cc` — WebRTC SCTP wrapper
- `third-party/` — other dependencies (opus, libvpx, ffmpeg, boringssl, etc.)

## Code Style
- **Naming**: PascalCase for types, camelCase for variables/methods
- **Language**: C++17 for tgcalls code
- **Formatting**: Standard C++ formatting

## Engine audit findings (July 2026)

> **Re-analysed 2026-08-19 — read this before acting on the audit doc.** An adversarial
> re-analysis re-verified every claim in `docs/engine-audit-2026-07.md` against the tree and
> **refuted six of them.** The refutations, and the fixes that followed, are recorded in that
> doc's own header and in "Fixes landed 2026-08-19" below. Do not act on a refuted section.

[`docs/engine-audit-2026-07.md`](docs/engine-audit-2026-07.md) records two investigations: why
Cloudflare TURN-only underperformed Telegram reflectors in an `InstanceV2Impl` A/B, and an audit
of `InstanceV2ReferenceImpl` + its custom PeerConnection networking stack. Read it before
touching relay/ICE code or drawing a conclusion from a relay-backend A/B. The load-bearing points:

- **`ReflectorPort::CreateConnection` keys signalled connections differently from inbound
  packets on UDP** (`SetResolvedIP` is gated on `PROTO_TCP` at `ReflectorPort.cpp:541`, while
  `HandleIncomingPacket:765` applies it unconditionally). Measured: 749 signalled relay
  connections sent 15,985 STUN pings and received **0** responses; every response lands on a
  peer-reflexive twin. **It affects every engine on `ReflectorPort`, 11.0.0 included**, wherever
  `network_reflector_resolve_remote_candidate_ip` is off (it is on by default, below). Do not read
  the prflx connections as a reflector advantage — 93% of them duplicate an already-signalled address.
- **11.0.0 (`InstanceV2ReferenceImpl`) is the production default call version; 13.0.0, 14.0.0 and
  18.0.0/19.0.0 run in optional A/B arms.** An 11.0.0 defect reaches every call. A defect in an
  arm's engine skews that arm's measurement, so there rank arm-asymmetric ones first.
- **Two arms are not measurable against each other today** — `packet_overhead_bytes` reads 8 vs
  28 and the route line's remote `turn:` reads 0 vs 1 for structural reasons unrelated to call
  quality. (The `"network": []` problem is FIXED — see below.) Never key an A/B metric on
  `remote_candidate().is_relay()`. A separate `relay_backend` field is not needed: `ReflectorPort`
  mints its local candidate as `reflector-<id>-<tag>.reflector` and that string already lands in
  `network[].network.local.address`, so reflector routes are identifiable in data you already have.
- **The injected port allocator loses no configuration vs the default** —
  `InitializePortAllocator_n` covers injected allocators too. That hypothesis is dead; don't
  re-open it. The real delta is *what the allocator points at*. NOTE: the audit's claim that the
  ICE-server mapping loop "silently drops hostname servers" is **refuted** — `IsComplete()` is
  `!IPIsAny(ip_) && port_ != 0` and `IPIsAny` returns false for `AF_UNSPEC`, so a hostname with a
  non-zero port passes. Only TCP servers are dropped there.
- **REJECTED** (2026-08-19 re-analysis) — ~~A directional 1:1 transceiver design needs
  `AddTrack` + `SetDirectionWithError(kSendOnly)` and an offerer-only pre-declared recvonly
  slot; pre-creating a recvonly transceiver on the *answerer* is actively harmful.~~ The
  2026-08-19 re-analysis rejected this directional recipe outright. Do not implement it — see
  "Do not implement" below.

### Fixes landed 2026-08-19

Unflagged (always on): the `~ReflectorPort` write-after-free and `Close()` iterator invalidation;
the incoming-video-sink use-after-free in all three PeerConnection engines; swallowed
`CreatePeerConnectionOrError` failure and its unguarded dereferences; unread SDP-observer errors
(which could deadlock renegotiation); the duplicate startup offer (every outgoing call offered
twice — 15.3% of outbound signalling bytes); the missing baseline network record (~77% of failing
11.0.0 calls uploaded `"network": []`); and the wasm cores' state semantics, which now match
11.0.0 (ICE `failed` non-terminal, 20s watchdog, 2s disconnect debounce, throttled ICE restart).
`InstanceV2CompatImpl` (14.0.0) got the same state semantics, the baseline record and the
transceiver-removal fix on 2026-10-11 (before that a 14.0.0 call that never connected reported no
state at all, forever).

**Three experiment flags**, read from the server-supplied `customParameters`:

| flag | reaches | effect |
|---|---|---|
| `network_reflector_resolve_remote_candidate_ip` | `NativeNetworkingImpl` → `InstanceV2Impl` → versions 7/8/9/12/13; also 11/14/18/19 | **default ON since 2026-10-27** (`getCustomParameterBoolDefaultTrue`; the server's explicit `false` turns it off); signalled relay connections can receive binding responses. The legacy `InstanceImpl` (2.7.7, 5.0.0) hardcodes it off |
| `network_disable_stun_when_unconfigured` | 11/14/18/19 | default off; stops sending unparseable STUN to reflectors |
| `network_reference_use_addtrack` | 11.0.0 | **default ON since 2026-10-12** (see "One-round negotiation" below); `false` restores the two-round shape |

Exercise them with the CLI's `--custom-params '<json>'` (caller) / `--custom-params2` (callee).

**`network_reflector_resolve_remote_candidate_ip` is on by default since 2026-10-27.** Checked
against a local stand-in reflector (this network blocks UDP to Telegram's), 4–8 CLI calls per arm
on 11, 13, 14, 18 and 19: with the flag off, signalled reflector connections got 0 binding
responses (92 and 120 pings on 11 and 13) and every call came up on a prflx twin; with it on (now
also with no key at all), every signalled connection got its response and was selected first. An
explicit `false` restores the old behaviour, and a mixed call (one side on) connects as before.
The collapse below was not exercised (one reflector port per side) and is the thing to watch in
the field.

**The side effect** — the connection key collapses
per *candidate*, not per *peer*, and one peer publishes several: `OngoingCallContext.swift` emits
the v4 and v6 entries of one reflector with the **same `reflectorId` and port**, and there is one
relay port per network with a fresh random tag. `SocketAddress::operator<` stops comparing
`hostname_` once `ip_` is set, so with the flag ON they collapse to one key and the collision guard
refuses the second — dropping a dual-stack peer's relay paths from two to one. (The related packet
misattribution is *already* today's behaviour on the peer-reflexive path, flag or not.) Only
"stop stamping the resolved IP on the inbound address, so both sides key on hostname" actually
removes the collapse, and it uniquely also fixes the pre-existing one — but it touches the
always-on path and needs its own window. `ReflectorPort::CreateConnection` refuses a connection
whose key already exists whether the flag is on or off (with it off it used to replace the existing
connection, destroying it even when selected). Under `network_standalone_reflectors` the original
bug does not exist while the collapse still does.

**Readout for that flag is relay-remote connections receiving binding responses** — *not* "prflx
count goes to zero", which the audit specified and which is wrong: peer-reflexive pairs are still
minted whenever the peer pings first.

**Call version 12.0.0 — release coordination.** The hardcoded 12.0.0 TCP reflector injection was
removed app-side. Those entries carried `id: 123456` and were appended *before* `reflectorIdList`
is built and sorted, so they shifted every real reflector's mapped id — and that id goes on the
wire as `reflector-<serverId>-<tag>.reflector`, which the peer prefix-matches. **A 12.0.0 call
between an updated and a not-yet-updated client gets zero signalled relay connections.** Do not
serve 12.0.0 until the build is fully rolled out.

### Do not implement

Each was proposed by the audit and is wrong: the `WebRTC-UseTurnServerAsStunServer/Disabled/`
one-liner (`BasicPortAllocator` bypasses the trial when the STUN set is empty — exactly the
reflector case); resolving the **local** relay candidate's IP (the peer-addressing tag travels only
inside the synthetic hostname, so this kills relay entirely); the sendonly/recvonly directional
transceiver recipe (for 11.0.0; 14.0.0's one-way transceivers are the 13.0.0 protocol's own channel
model, which it must speak, not this recipe); `AddTrack` in `InstanceV2CompatImpl` (it would be actively wrong there: the 13.0.0 protocol
keeps each direction on its own m-line, and `created_by_addtrack` would let PeerConnection attach
our send transceiver to the peer's channel); a Swift `return []`
credential filter; and re-anchoring `stop()`'s `baseTimestamp` (13.0.0 shares the
construct and emits no version key to key the discontinuity on).


## mtproto transport on the PeerConnection engines (11.0.0, 14.0.0, 18/19)

`network_use_mtproto` works on `InstanceV2ReferenceImpl` (11.0.0),
`InstanceV2CompatImpl` (14.0.0) and `CallCoreHost` (18/19): full mtproto, zero
DTLS, wire bytes identical to 13.0.0 (`mtproto(RTP)`, `mtproto(0xdcdcdcdc ||
SCTP)`). Default off. Design record:
telegram-ios `docs/superpowers/specs/2026-09-16-tgcalls-mtproto-dtls-slot-design.md`.

14.0.0 needs it for more than an A/B: its peer is an `InstanceV2Impl` (8.0.0, or
13.0.0 under `network_kcp_experiment`), which honours the flag in
`NativeNetworkingImpl`. A one-sided flag pairs DTLS with mtproto and fails
(`Bad incoming data hash`, no media).

**Shape.** Two settings that MUST travel together, both from one boolean:

1. `PeerConnectionFactoryInterface::Options::external_transport_security = true`
   before `CreatePeerConnectionOrError`. A tgcalls seam in the vendored webrtc:
   plain `RtpTransport` (no SRTP) and no SRTP requirement in `BaseChannel`,
   while DTLS stays *enabled* so certificates, fingerprints, `a=setup`, the
   SCTP factory and the data-channel answer are stock.
2. `PeerConnectionDependencies::dtls_transport_factory =
   MtProtoDtlsTransportFactory(key)`. Another seam; it puts
   `v2/MtProtoDtlsTransport` in the DTLS slot.

`MtProtoDtlsTransport` never handshakes (the shared key exists before the call
starts), reports `kConnected` the first time ICE is writable, stores the
certificate and remote fingerprint it is handed and verifies neither, and
answers "no SRTP suite" to anyone who asks. `flags` is ground truth in both
directions, as in 13.0.0's `MtProtoPacketTransport`: `PF_SRTP_BYPASS` (RTP and
RTCP from `BaseChannel`) is framed bare, `0` (SCTP from `DcSctpTransport`) gets
the prefix; on receive the prefix becomes `flags 0` and its absence
`PF_SRTP_BYPASS`, so `DcSctpTransport` (skips `flags != 0`) never parses media.
`SendPacket` returns the CALLER's byte count.

**Both ends must have the flag.** Safe in production because
`phoneCall.custom_parameters` is delivered identically to both participants,
but know the failure shape: with DTLS enabled for SDP on both sides a one-sided
flag no longer fails fast at SDP. The mtproto side reports connected as soon as
ICE is writable and sends frames the stock side drops; the stock side's DTLS
ClientHellos fail our hash check, one `ERROR! Bad incoming data hash.` line
each, until the 20 s watchdog gives up.

**Expected log lines in a healthy mtproto call**, so nobody chases them:
`Creating UnencryptedRtpTransport` twice (upstream spells it "becayse"); exactly
one `DtlsTransport in connected state has incomplete TLS information` per
transport (the stats wrapper asking for cipher suites we do not have; fields
come back absent, which is correct); and zero `Bad incoming data hash`.

**Why not the obvious routes** (each was shipped or tried and cost a regression):

- `Options::disable_encryption` (2026-09-01 to 2026-09-16). It also turns off
  certificates, fingerprints and the SCTP factory, so three behaviour patches
  in the fork had to put them back, and the SDP one was missing at first: the
  answer rejected the data section on every negotiation and both peers
  renegotiated in a loop for the whole call (6 s loopback: 4,765
  `SetLocalDescription` on 11.0.0 versus 4). That storm was the dominant cause
  of the 2026-09 A/B regression.
- An ICE-level decorator below the inactive `DtlsTransport`. Stock DTLS drops
  `flags` on send and forces 0 on receive, so the decorator had to guess the
  packet type and every media packet was also fed to dcsctp (copy, CRC32c,
  an `LS_ERROR` line each). Its `SendPacket` also returned the ciphertext
  length; `RtpTransport` reads that as a failed send and, with the ICE
  channel's never-cleared ENOTCONN, dropped ready-to-send and paused the
  pacer while packets were going out.
- Subclassing `DtlsSrtpTransport`, subclassing `P2PTransportChannel`,
  socket-level mtproto: see the design record.

**Verification is not "the call connects".** Run
`tgcalls_cli --mode p2p --duration 6 --version {11.0.0,18.0.0,19.0.0}
--custom-params '{"network_use_mtproto":true}' --custom-params2
'{"network_use_mtproto":true}' --log-file …` and require: `Rejected data channel
transport` 0, `SetLocalDescription` 2 for 11.0.0 (one per side since 2026-10-12; 4 for 18/19), `OPEN_ACK` 1, `PARSE_FAILED` 0,
`Creating DtlsSrtpTransport` 0, zero DTLS handshake lines, a log the size of a
plain call (~750 lines / 6 s). `//submodules/TgVoipWebrtc:mtproto_dtls_transport_test`
pins the transport contract over a real `RtpTransport` and `DcSctpTransport`.

## One-round negotiation and the DTLS-role backstop in 11.0.0 (2026-10-12)

Two defects shared by every `InstanceV2ReferenceImpl` build, found in the 2026-10-11 Android
log sample (`getlogstgcalls/analysis/FINDINGS-android.md`), fixed here and pinned by
`tools/cli/run-negotiation-tests.sh` (four p2p scenarios; run it after the CLI build):

- **Every call took two offer/answer rounds.** Both sides pre-create their audio transceiver with
  `AddTransceiver`, and WebRTC's `FindAvailableTransceiverToReceive` only associates a remote
  m= section with a local transceiver that was *created by `AddTrack`*. So the callee answered
  the caller's `m=0` **recvonly**, then immediately offered its own audio as a new m-section
  (`BUNDLE 0 1 2`): 4 `SetLocalDescription` per call, the callee's audio delayed by one signaling
  round trip (~1–2 s over SCTP in the field), and a glare window on every call.
  `network_reference_use_addtrack` is now default ON and covers the camera too
  (`addSendTransceiver`): the callee's answer is `sendrecv` and a plain or video call is 2
  `SetLocalDescription`, 1 offer. `AddTrack` never reuses a transceiver that has sent
  (`has_ever_been_used_to_send`), so a camera toggled off and on still gets a fresh m-line, as
  before. Under 30% signaling loss with mid-call cameras the old shape lost one side's video in
  4 of 8 runs, the new one in 1 of 8 (a lost answer the callee's glare rule then ignores for the
  rest of the call; pre-existing, not addressed).
- **A rejected answer left the caller without a DTLS role, and it then answered a colliding
  offer as a second DTLS client.** The Android app attaches the camera after `start()`, and its
  tgcalls copy offers straight from `setVideoCapture()`, replacing the pending offer; the
  callee's answer to the first offer is rejected (`The order of m-lines in answer doesn't match`)
  but has already made the callee the DTLS client (`setup:active`). When the callee's own offer
  then arrives, WebRTC answers `actpass` with `active` unless the local role is already server,
  so both sides are clients: `write_alert fatal unexpected_message`, `DTLS transport error,
  code=1` on a connected ICE path, every later SDP `Failed to set SSL role`, and nothing
  recovers (43 of 200 Android calls). `sendLocalDescription()` now remembers that the peer
  answered `setup:active` (accepted or not) and, when answering an offer in that state, creates
  the answer explicitly and sends it as `setup:passive` (log line `answering with
  setup:passive`; the role is set on the created description and applied from the CreateAnswer
  callback on the signaling thread, so nothing can land between creating and applying it). It
  runs on the side that rejected the stale answer, i.e. the side whose own offer was replaced:
  it protects a build that carries it from its own mid-flight re-offer, and does nothing for a
  peer that re-offers against it (an unfixed Android caller still ends up client-vs-client with
  a fixed callee). On iOS it is dormant, since `requestRenegotiation()` never replaces an
  in-flight offer; it matters for the Android port. WebRTC's own `OnRenegotiationNeeded` goes
  through `requestRenegotiation()` too (since 2026-10-22, as Android's `03d7b86` does), so no
  path offers outside a quiet stable state. That change measured neutral in the CLI: the
  PeerConnection's signaling thread is the media thread, so a stale event could never replace
  an in-flight offer; it only merges a possible redundant offer round. `network_reference_immediate_capture_renegotiation`
  (CLI-only: read under `TGCALLS_ALLOW_TEST_KNOBS`, defined for `tgcalls_core` and never for the
  objc_library) restores the pre-2026-09-17 immediate offer so the CLI can reproduce the chain
  (`android-late-cam`, `android-glare` in the test script: 500 ms fixed signaling delay, caller
  camera at 2.6 s, callee camera at 2.8 s — the SCTP handshake puts the first offer at the callee
  at ~2.5 s; `android-glare-early-data` runs it with `network_sctp_send_before_connected`, which
  brings the offer to ~1.5 s, at 1.6/1.8 s, and `android-glare-fast-path` adds
  `network_sctp_fast_path` (offer at ~0.5 s, cameras at 0.6/0.8 s). All assert their `answering with setup:passive` line,
  so a handshake change that moves the window fails the scenario instead of emptying it). **`android-late-cam` fails about one run in five on its own** (14 of 72 parallel
  runs, 2026-10-22, before and after the change above alike), so one red run there is not a
  regression. When the SCTP handshake hands the callee the first offer and its replacement
  together, the callee is still applying the first, ignores the replacement as glare and
  answers the first; the caller rejects that answer and the call never connects. It is the
  production shape of an old Android caller (13.0.0 and earlier re-offer at once) against any
  13.x callee, and nothing fixes it yet: the callee would have to queue an offer that arrives
  while it answers instead of ignoring it, since it has no offer of its own. A camera `AddTrack` may also reuse the recvonly transceiver carrying the peer's
  video; `SetCodecPreferences` is then skipped (the transceiver has a `mid()`), since the
  sender-only list must not narrow an m-line the peer already negotiated.

Not fixable inside a PeerConnection: once both `DtlsTransport`s hold a role and a stream
(`SetDtlsRole` refuses to change it while `dtls_` exists), no ICE restart recovers a
client-vs-client handshake; only the prevention above does.

## AV1 in InstanceV2ReferenceImpl (10.0.0, 11.0.0)

Only `InstanceV2ReferenceImpl` offers AV1. It encodes with SVT-AV1 (`tgcalls/av1/SvtAv1Encoder`) and decodes with
VideoToolbox where the chip decodes AV1 in hardware (`platform/darwin/Av1VideoToolboxDecoder`, `TGRTCVideoDecoderAV1`),
else with WebRTC's dav1d decoder. The decoder is chosen once, at creation; there is no fallback from VideoToolbox to
dav1d at runtime.

- **The factories are opt-in.** `PlatformInterface::makeVideoEncoderFactoryWithAv1(preferHardware, allowAv1Encoding)`,
  `makeVideoDecoderFactoryWithAv1()` and `canEncodeAv1Realtime()` are non-pure with AV1-free defaults; only the Darwin
  and fake platforms override them, under `TGCALLS_ENABLE_AV1`. Every other engine, and Android, desktop and UWP, keep
  their factories. `DarwinInterface::supportsEncoding(AV1)` stays false.
- **AV1 is appended last** (`av1/Av1VideoCodecFactories`), so the codecs before it keep their payload types.
- **Both AV1 factories, encoder and decoder, list every format with the SDP parser's fmtp defaults**
  (`WithSdpDefaultParameters`, mirroring `BackfillCodecParameters` in `pc/webrtc_sdp.cc`: VP9 `profile-id`, H264
  `packetization-mode`, AV1 `profile` / `level-idx` / `tier`, H265 `level-id` / `tx-mode`). Two exact-equality
  comparisons depend on it:
  - A pin needs exact parameter equality between the sender's own codec list and the negotiated codec
    (`Codec::MatchesRtpCodec`), and a negotiated codec comes from a parsed description with the defaults filled in. A
    bare `AV1`, or Darwin's bare `H265`, can never be pinned ("Attempted to use an unsupported codec for layer 0").
  - A two-way video line's codec list takes the **decoder's** parameters (`NegotiateCodecs(recv, send)` in
    `pc/media_session.cc` keeps "ours"), and the camera's codec preferences, built from the encoder's list, match it by
    exact equality (`MatchCodecPreference`). An encoder side with the defaults against a decoder side without them drops
    AV1, H265 and VP9 from every offer and answer.

  So the encoder wrapper adds them, and the decoder side gets `WrapDecoderFactoryWithSdpDefaults`, on Darwin around the
  ObjC factory (which lists bare formats). The fake platform is composed the same way, its dav1d wrapper listing a bare
  `AV1`, so the CLI runs Darwin's shape. The wire is unchanged, since the peer's parser fills the same values, and so are
  offer/answer intersections, whose sameness checks apply the defaults. Each inner factory is handed its own format
  back. Tests in `av1_platform_factories_test`: `TestSdpDefaultsMatchTheParser` ties the defaults to the parser, and
  `TestAv1EncoderAndDecoderFormatsAgree` checks that the two sides agree.
- **Every device lists AV1 for sending; the pin decides what is sent.** A sendrecv m-line carries the intersection of
  send and receive codecs (`pc/media_session.cc`), so a device that may only receive AV1 still lists it as a send codec.
  After every completed negotiation round (our answer applied in `kStable`, or the peer's answer applied),
  `applyVideoSendCodecPin()` sets `encodings[0].codec` through `SetParameters`, with no renegotiation
  (`VideoSendCodecCandidates`, `PinVideoSendCodec`):
  - When this side may send AV1, the candidate is AV1 alone. If that pin is rejected, the default codec stays.
  - Otherwise the candidates are H265, then H264, then the rest, never RTX, RED or FEC. A rejected pin moves on to the
    next candidate only while the sender still sends AV1. A sender already off AV1 keeps its codec.
  - When AV1 was not negotiated, or this side does not offer it, nothing is pinned: a peer without AV1 gets today's
    call, the default codec.

  A renegotiation keeps a pin whose codec is still negotiated and clears one that is not (`SetSenderParameters` in
  `webrtc_video_engine.cc`).
- **Nothing is pinned before the first round.** A codec set then goes into the sender's init parameters, which `SetSsrc`
  applies wholesale, and against a peer without that codec the whole set is rejected, `max_bitrate_bps` included, with
  the error ignored. The first frames can therefore come from the default codec's encoder for a few milliseconds before
  the pin lands.
- **The refusing encoder is the backstop.** A side not allowed to encode AV1 gets `CreateRefusingAv1Encoder()`, whose
  `InitEncode` fails, so WebRTC switches encoders (`RequestEncoderSwitch`) if AV1 is ever its default (an offer that
  leads with AV1).
- **Who may send AV1:** `video_av1_send`, the power input, and the chip gate (`av1/Av1DeviceGate`) or
  `video_av1_send_any_device`. The gate reads `hw.cpufamily` against a deny-list: the Apple families before A18/M4
  (which LLVM's `getHostCPUName` maps to `apple-a17`, `apple-m3` and older) and every Intel family. An unknown family
  counts as capable. An x86 build never encodes AV1, on an Intel Mac or under Rosetta.
- **`customParameters` keys** (`av1/Av1SendCodec`):
  - `video_av1` (default true): false keeps AV1 out of the call's factories, so it is neither offered nor decoded.
  - `video_av1_send` (default true): false never sends AV1, but still offers and decodes it.
  - `video_av1_send_any_device` (default false): true lets a device the chip gate excludes send AV1.
  - CLI-only, read under `TGCALLS_ALLOW_TEST_KNOBS`: `video_av1_test_device_incapable` (this side behaves as an older
    device), `video_av1_test_offer_av1_first` (AV1 leads the camera's codec preferences, as a peer's stock list may)
    `video_test_h264_level` (this side's factories list H264 at that level byte, e.g. `"29"`, as a device whose
    H264 level differs from its peer's does; `WrapEncoderFactoryWithH264LevelForTesting`) and
    `video_av1_test_encoder_fails` (this side's AV1 encoder fails `InitEncode`; `WrapEncoderFactoryWithFailingAv1ForTesting`).
- **The power input:** `Instance::setVideoSendAv1AllowedByPower(bool)`, a no-op for every other engine. This engine
  keeps the value and re-pins at once; set before the camera's first round, it decides that round's pin. The app
  computes it with `Av1SendPowerPolicy` (TelegramVoip), which `PresentationCall` feeds from Low Power Mode, the thermal
  state and the battery level. `OngoingCallContext` keeps the latest value and replays it when the native context is
  created: the native context exists only once the audio session is active, which is later than the first value. AV1 sending stops at once in Low Power Mode, below 20% battery, or at a serious or
  critical thermal state. It returns only when all three are clear, with the battery at 25% or more (or unknown), and
  30 s after the switch away. Charging is not read.
- **The encoder** runs SVT-AV1 in its RTC mode: low delay, CBR, `enc_mode` 11, `level_of_parallelism` 3, no periodic
  keyframes, full range. A keyframe on request carries the sequence header. Rate changes go through SVT's events without
  a restart, and frame-rate changes only when the rate moves by more than 10%. A new resolution re-initialises the
  encoder: SVT's `RES_CHANGE_EVENT` needs 8-aligned sizes and cannot grow past the first size. Never call
  `svt_av1_enc_get_packet` after a failed `svt_av1_enc_send_picture`: in low delay it blocks forever. QP is on SVT's
  0–63 scale (scaler thresholds 30/52).
- **Debug controls** (the app's call-screen overlay behind Debug Settings, any 10.0.0/11.0.0 call, with or without AV1):
  `Instance::setVideoSendCodecOverride(name)` pins the camera sender to every negotiated variant of the named codec
  (`VideoSendCodecOverrideCandidates`), over the power and chip gates (forcing AV1 on a device the gate refuses reaches
  `RefusingAv1Encoder`, and WebRTC then falls back to VP8); a codec not negotiated is logged and changes nothing. An
  empty name hands the choice back: where the engine pins (AV1 negotiated) its pin replaces the override's; elsewhere
  the codec sent before the override is pinned again and the pin then dropped, because dropping a pin alone keeps
  WebRTC on the pinned codec until the next negotiation. `setVideoSendMaxBitrateKbps(kbps)` sets the sender's
  `max_bitrate_bps` (0: the default 1200 × 1024), also for a camera added later; it is a cap, so raising it shows only
  as far as the bandwidth estimate goes. `setVideoSendMaxResolution(lines)` sets the sender's
  `scale_resolution_down_to` to lines × 16/9 by lines (720: 1280x720; 0: none, the source's own size), also for a
  camera added later: WebRTC turns that box to the frame's orientation (`EncoderStreamFactory`) and never scales up, so
  a portrait camera limited to 720 goes out at 720x1280 at most. It is a limit too: the bandwidth estimate and the
  quality scaler may still send less. `getVideoStatsLine()` returns the latest `video stats` line, from any thread.
  All apply at once, without a renegotiation; every other engine ignores them.
- **A failing AV1 encoder** (not created, `InitEncode` failed, `Encode` failed: SVT-AV1 at a preset its RTC build lacks
  did on device) is replaced by the codec this side would pin next, never WebRTC's default VP8. The engine wraps its
  encoder factory last (`WrapEncoderFactoryWithAv1Fallback`, `av1/Av1EncoderFallback`): AV1 encoders report their
  failures, and the factory's encoder selector answers WebRTC's `OnEncoderBroken` for a broken AV1 encoder with the
  first of `VideoSendCodecCandidates(available, false)` (H.265, else H.264), refreshed at every pin. Without a selector
  WebRTC's `RequestEncoderSwitch` picks VP8. The engine then stops sending AV1 for the call (`onAv1EncoderFailed`:
  `the AV1 encoder failed (<side>)` in the log) and pins that codec; a debug override to AV1 is ignored from then on.
  Any other broken encoder keeps WebRTC's own choice (the inner factory's selector, else VP8).
- **Pins and the H.264 level.** WebRTC matches a pinned codec against the sender's own codecs and against the negotiated
  ones. A device's own H.264 `profile-level-id` and the one negotiated with a peer at another level differ (an iPhone
  and a simulator: `640c1f` / `640c29`), so with exact matching no H.264 pin could pass both checks ("Attempted to use
  an unsupported codec for layer 0"): the debug override failed, and the power fallback skipped H.264 for software VP8
  against a peer without H.265. The vendored WebRTC carries upstream's level-insensitive matching as a backport
  (telegram-ios `submodules/TgVoipWebrtc/CLAUDE.md`, the seams table); `av1-debug-h264-levels` pins it.
- **Log lines:**
  - `InstanceV2ReferenceImpl: AV1 offered, encoding allowed: <0|1> (<caller|callee>)` or `AV1 not offered (<side>)`,
    once per call.
  - `video send codec pinned to <codec> (<side>)` for each pin, and `pinning the video send codec to <codec> failed: …`
    when the sender rejects one.
  - `AV1 sending paused|allowed by power (<side>)`.
  - `video send codec override: <codec> (<side>)`, `… override cleared (<side>)`, `… override <codec> is not
    negotiated (negotiated: …) (<side>)`, `video send codec pin removed (<side>)`, `video send max bitrate: N kbps|default
    (<side>)` and `video send max resolution: WxH|default (<side>)`.
  - `SvtAv1Encoder: initialized WxH, N kbps` and `Av1: encoding refused on this device`.
  - `video stats (<side>): send <codec> (<encoder>) WxH, F fps, encode E ms/frame, B kbps (target T), qp Q,
    keyframes K, quality limit <reason>; receive <codec> (<decoder>) WxH, …, decode D ms/frame, …, dropped N,
    freezes N; process CPU P%`, every 5 s of a call with video, any codec (`v2/VideoStatsLog`, from
    `PeerConnection::GetStats`). Rates are over the 5 s interval; per direction it reports the stream that advanced
    most; `no frames` when none did; QP is left out when the codec reports none (dav1d). Process CPU is the whole
    app's, 100% being one core, so the load of a codec shows as the difference when the codec changes mid-call (Low
    Power Mode switches AV1 off). The encoder names are WebRTC's (`SvtAv1`, `VideoToolbox`); the decoders' too
    (`dav1d`, `VideoToolboxAV1`).
- **Tests:**
  - `tools/cli/run-av1-tests.sh`: fifteen p2p scenarios. They cover both sides on AV1, an incapable callee (including
    against an offer led by AV1), both killswitches, a peer without AV1 (no pin on either side), 10.0.0, late cameras,
    a mid-call power flip and power off before the camera. Each asserts the pins, the SetLocalDescription count and
    frames both ways; the both-sides scenario also its `video stats` lines and a send rate at the 30 fps cap. Three
    more drive the debug controls: H264 at 300 kbps mid-call and back (AV1 negotiated), VP8 and back against a peer
    without AV1 (the pin removed), and 360p mid-call and back (`av1-debug-max-resolution`: the caller's stats lines
    send 640x360, then 1280x720 again; the callee's stay at 1280x720). A fourteenth forces H264 on both sides with the
    callee's H264 at another level (`video_test_h264_level`). A fifteenth fails the caller's AV1 encoder
    (`video_av1_test_encoder_fails`): the caller must go on with H264, never VP8.
  - Host tests: `svt_av1_api_test` (`//third-party/svt-av1`), `svt_av1_encoder_test`, `av1_round_trip_test` (SVT-AV1,
    then WebRTC's AV1 packetizer and depacketizer, then dav1d), `av1_videotoolbox_decoder_test` (bit-exact against
    dav1d, macOS only), `av1_platform_factories_test`, `av1_send_codec_test`, `video_stats_log_test` (the stats line), `av1_encoder_fallback_test` (the selector and the
    failure reports).

## AV1 in group calls (the screen share)

Both group engines receive AV1 and send it, for the in-app screen share only, in one of three ways
(`GroupInstanceDescriptor::av1ScreencastLayers`, `GroupAv1ScreencastLayers`). The rules below are
`GroupInstanceCustomImpl`'s; how `GroupInstanceReferenceImpl` does the same through PeerConnection is its own bullet.

- **Every** (the descriptor's default; what the iOS app sent until 2026-12-09, Top since): both layers in AV1, as
  WebRTC's own AV1 simulcast with L1T3 on each:
  the shape Jitsi's AV1 path switches between. The production bridge does not take that path yet and forwards only the
  low layer (below), so the app does not ship this until the server maps the Dependency Descriptor.
- **Single**: one layer at full quality, AV1 as the sender's own codec. A receiver without AV1 sees nothing of the
  share.
- **Top** (what the iOS app asks for since 2026-12-09, `OngoingGroupCallAv1ScreencastLayersTop`, still behind its Debug
  switch): the top of two layers in AV1, the 240p layer in H264, so a receiver without AV1 still sees the screen. Jitsi
  can't forward it: its `VideoParser` keeps one codec parser per sender and its `AdaptiveSourceProjection` one projection
  context per source, and both are replaced whenever a packet's codec differs from the last one's, so with the two layers
  interleaved a viewer gets only keyframes (3–5 a second on the test servers, which map the descriptor; on production
  it kept the H264 layer, the sender asked for a keyframe about every 350 ms). That is a bridge change.

The rules:

- **Payload types** (`group/GroupVideoPayloadTypes`): the group calls' fixed table, VP8 100, VP9 102, H264 104 (each
  with RTX at +1, numbered over the codecs a device has, as before) and, in builds with `TGCALLS_ENABLE_AV1`, AV1
  **106** with RTX **107** on every device (fmtp `profile` 0, `level-idx` 5, `tier` 0: `groupAv1VideoFormat()`, the AV1
  factories' SDP defaults). Other clients must use the same numbers.
- **Receiving**: CustomImpl's incoming channels list the whole table; the reference engine pins AV1 106 in its offers
  (`mungeVideoCodecsInOffer`) and answers it on every recvonly m-line whose offer lists it. Both use
  `makeVideoDecoderFactoryWithAv1()`, in the same change as the table on purpose: WebRTC refuses a *whole* receive codec
  list holding one codec its decoder factory lacks (`GetChangedReceiverParameters`, "unsupported video codec"), which
  would stop all incoming video. A receive stream switches between H264 and AV1 decoding as the SFU moves it between
  the share's layers (stock libwebrtc, no change).
- **The layer count is decided at the join** (`groupAv1JoinsWithSingleLayer`, in `generateSsrcs`): the share's SSRCs go
  into the join request, before the server's answer says whether it takes AV1. Single joins with one layer whenever this
  side could send AV1 (the switch, the in-app share, not encrypted, the chip); a server without AV1 then gets that layer
  in H264. Otherwise a screen share has two layers.
- **When the share sends AV1** (`group/GroupAv1Decision`, checked in this order, the first failure logged): the Debug
  switch (`GroupInstanceDescriptor::allowAv1ScreencastSending`), the in-app share (`iosInAppScreencast`), not encrypted
  (`e2eEncryptDecrypt` unset: the frame transformer would encrypt the OBU headers the AV1 packetizer reads; every
  conference is encrypted), the SFU's join response lists `AV1` (`groupPayloadTypesListAv1`, name only), the chip
  (`canEncodeAv1Realtime()`), base codec H264, then the layers: exactly one in Single, two or more in Top and Every.
  Decided in `createOutgoingVideoChannel`; a new share or a rejoin decides again.
- **How**: only with the switch on does the in-app share build its encoder factory with
  `makeScreencastVideoEncoderFactoryWithAv1TopLayer` (`av1/Av1TopLayerFactory`; Darwin: VideoToolbox H264, fake:
  OpenH264); otherwise the factory is today's. That factory lists AV1 (so a negotiated 106 survives WebRTC's match
  against the encoder factory). While the engine's `Av1TopLayerSwitch` is on:
  - Single: the outgoing channel lists AV1 106/107 first, the send codec, and H264 104/105 after it. The factory's AV1
    encoder is `CreateAv1TopStreamEncoder(SVT-AV1)` without a fallback, so a failure reaches WebRTC, and the factory's
    encoder selector answers WebRTC's `OnEncoderBroken` for the AV1 sender with H264 and tells the engine. An AV1
    stream cannot go on in H264 by itself: WebRTC sends each stream's images with that stream's payload type.
  - Every: AV1 first in the send list too, and WebRTC's AV1 simulcast: L1T3 on each encoding (with its
    `scale_resolution_down_by`: without both WebRTC sends AV1 as one stream, `IsCodecDisabledForSimulcast`), which the
    table's AV1 lists (`scalability_modes`, else `SetRtpSendParameters` refuses it) and the factory reports as supported
    (`QueryCodecSupport`, else WebRTC replaces it by L1T2). The factory's AV1 encoder is tgcalls'
    `CustomSimulcastEncoderAdapter` whose every-stream hook makes each stream a `CreateAv1TopStreamEncoder(SVT-AV1)`
    without a fallback; a failure goes the way of Single, and the engine then clears the scalability modes
    (`onAv1TopLayerFailed`, `adjustVideoSendParams`).
  - Top: WebRTC's mixed-codec simulcast (`WebRTC-MixedCodecSimulcast`, on in both engines' field trials). The
    outgoing channel lists H264 104/105 first, the send codec, and AV1 106/107 after it; each encoding names its codec
    (`setGroupAv1TopLayerCodecs`, `GroupVideoPayloadTypes`: the negotiated H264 below, AV1 on the top layer), from
    which WebRTC sends each stream with its own payload type, packetizer and RTX (106/107 for the top one). The encoder
    is tgcalls' `CustomSimulcastEncoderAdapter` with a stream hook: the highest-quality stream of two or more is
    `CreateAv1TopStreamEncoder(SVT-AV1)` with a failure callback, the others H264 (the adapter's cached encoders stay
    with their stream). When AV1 fails the top stream sends nothing more and the engine names H264 on every encoding
    (`onAv1TopLayerFailed`; an encoding left without a codec would keep the last one), which recreates the encoder with
    an H264 top stream: an H264 image on the AV1-configured stream would go out as AV1. The factory refuses AV1 as the
    whole sender.
- **The Dependency Descriptor**: Jitsi's AV1 path reads the AV1 RTP Dependency Descriptor, where it finds frames,
  keyframes, temporal layers and their dependencies. While the share sends AV1 its outgoing channel registers the extension
  (both descriptions: WebRTC takes the send extensions from the remote one) at the ID the join response's video
  `rtp-hdrexts` give its URI, else 11 (`groupDependencyDescriptorExtensionId`, `GroupVideoPayloadTypes`; none when the
  server gives 11 to another extension). WebRTC writes it from the encoder's `generic_frame_info` and, on keyframes,
  `template_structure` (`SvtAv1Encoder`'s L1T1 or L1T3 structure, below). Camera and H264 senders do not send it. Every
  incoming video channel registers it at the same ID (in AV1 builds), so a viewer finds an AV1 sender's frames and their
  dependencies there.
- **`GroupInstanceReferenceImpl`** (the app's in-app share on the reference engine) sends the same three ways with the
  same factory, decision, switch and fallback, through PeerConnection:
  - It decides in `setJoinResponsePayload`, before the first answer (base codec H264, its only one), and only for a
    `Screencast` connection: its main connection that sends the screen as its camera video keeps three H264 layers.
  - Its answer's outgoing m-line is the send side: Single and Every list the table's AV1 106/107 (with L1T1/L1T3) first
    and H264 after it, Top H264 first and AV1 after it. Every's L1T3 goes on each encoding through the sender's
    `SetParameters` (`applyScreencastEncodingIfNeeded`, also as soon as the answer is applied), which checks it against
    the sender's codec preferences, the engine's send codecs: so the AV1 screen-share factory's AV1 format lists L1T1 and
    L1T3 too (`AddGroupAv1Format`).
  - The descriptor's ID: an extension ID can't be re-mapped once negotiated (`ValidateRtpExtensions`), and PeerConnection
    offers `repaired-rtp-stream-id` at 11 and `rtp-stream-id` at 10, which an SSRC-signalled group sender never uses. So
    an AV1 share instance (`_av1TopLayer` set) drops both from every video m-line from its first offer on, and its
    answer's outgoing m-line carries the descriptor at the server's ID while AV1 is sent
    (`groupReferenceVideoHeaderExtensions`). A server ID the first offer gave another extension: no descriptor, logged.
  - Reference viewers do **not** register the descriptor (their offers are PeerConnection's, `repaired-rtp-stream-id` at
    11 included), and order an AV1 sender's frames without it. Registering it on them made the harness's quality
    switches stall, the custom viewers' too (`--participants 3 --reference-participants 1 --screencast-participants 0
    --av1-screencast --sfu-av1 --video-quality-switch 3000`: about 4 runs in 10 against 0 in 30); the cause was not
    found.
  - Single joins with one layer and no SIM group, as CustomImpl.
- **Temporal layers** (`SvtAv1Encoder`): L1T3 when the encoding asks for it (Every), else L1T1. SVT-AV1 in RTC
  low-delay CBR encodes three temporal layers anyway (`hierarchical_levels` 2, its default there: a mini-GOP of T2, T1,
  T2, T0), and at the RTC presets above M10 (mrp level 0) with one reference per frame, which is WebRTC's L1T3 exactly:
  T0 the previous T0, T1 and the first T2 the newest T0, the second T2 the T1 after it (`pd_process.c`, LD CBR HL2). Each
  frame is described from the temporal layer SVT reports (`temporal_layer_index`); a mismatch with the L1T3 prediction
  is logged (`SvtAv1Encoder: SVT encoded T<n> where L1T3 predicted …`) and the config rebuilt from SVT's. L1T1 describes
  every frame as depending on the one before, which covers SVT's references. A higher preset or more references would
  break the L1T3 description: `av1_round_trip_test` decodes T0 alone and T0+T1 and requires the very pictures of the
  full stream.
- **The AV1 encoder wrapper** (`av1/Av1TopStreamEncoder`) hands SVT-AV1 the stream's settings as AV1 and holds AV1 to
  **60 fps**, the share's own rate, itself, dropping frames above it (never one carrying a keyframe request) and rating
  SVT for at most 60: a cap on the encoding's `max_framerate` would outlive a fallback, because WebRTC changes that
  without re-initialising the encoder. Until 2026-12-14 the cap was 30, for the software encoder's sake, and a Duo
  share's AV1 layer went out at exactly 30 fps beside its H264 layer's 57 (`kAv1TopStreamMaxFramerate`); what 60
  costs the sender's CPU is read from its `VideoSendStream stats` (`encode_usage_perc`). With a failure callback (Top) it never surfaces an AV1 failure (WebRTC
  would move the whole sender to another codec): the stream stops for good and the engine is told; without one
  (Single, Every) it returns the failure.
- **The production bridge** (Jitsi Videobridge; Telegram's fork, not in this repo) learns header-extension IDs only from
  the server's signaling for each endpoint, and production gives it no Dependency Descriptor (the join response's video
  `rtp-hdrexts` are 2, 3 and 13). So it parses no AV1 and forwards it on its generic path, which passes **only the
  source's first SIM SSRC, whatever quality the viewer asks for**, and strips the descriptor. Single works because its
  one layer is that SSRC; Every's top layer and Top's AV1 layer never reach a viewer, while the bridge's DebugMessages
  name the top layer as the target (it labels two layers 180p/360p by position) and it asks for no keyframes. Viewers
  then order AV1 frames without the descriptor: WebRTC's sequence-number ref finder, `Generic frame … has no GoP` in
  their log. Mapping the descriptor is a server change (its URI at one ID, 11 as clients default to, in every
  endpoint's video extensions, and in the join response); nothing on the client reaches it. The test servers map it at
  11, and Every's top layer reaches viewers there.
- **Retransmission**: on the production SFU a viewer's NACKs for the AV1 stream went unanswered (`removed from NACK list
  due to max retries`, about 20 a minute at steady state, each a 3 s stall until a keyframe), where the H264 share's were
  answered. The CLI cannot show either side of it: the Go SFU does not forward NACKs.
- **Log lines**: `GroupAv1: dependency descriptor as header extension <id>`, `GroupAv1: screen share layers: AV1` (Single; Top: `H264, AV1`; Every: `AV1, AV1`), `GroupAv1: not
  sending AV1: <reason> (layers: <n>, <codec>)` (only with the switch on), `GroupAv1: the AV1 encoder failed; the
  share|layer goes on in H264`, `Av1TopLayer: the share is one AV1 stream` / `the share is AV1 simulcast, an AV1 encoder
  per stream` / `the top stream is encoded with AV1`, `Av1TopLayer: the AV1 sender broke; switching it to H264`,
  `Screencast send parameters for WxH, applied: {…, L1T3}` (Every; `GroupRef: …` from the reference engine),
  `SvtAv1Encoder: initialized WxH, N kbps`, `SvtAv1Encoder: keyframe WxH, N bytes` (keyframes come only on request, so
  these count the requests), `Av1TopStreamEncoder: …` on a failure.
- **Tests**: host `group_video_payload_types_test` (also the reference engine's video header extensions),
  `av1_top_stream_encoder_test`, `av1_top_layer_factory_test` (real OpenH264 and SVT-AV1
  through the adapter, the single AV1 stream, AV1 simulcast, the AV1 format's scalability modes),
  `group_av1_decision_test`; `tools/cli/run-group-av1-tests.sh` (24 scenarios; for a reference-engine sharer: every,
  its quality switches, a failing encoder, a server without AV1, single, single with the descriptor at 12, encrypted,
  top, each with every peer hearing the screen audio. For a custom sharer: with `--av1-screencast-layers every`, the
  default, both layers AV1 at <= 31 fps with L1T3 and the descriptor on every packet, quality switches between them, a
  failing AV1 encoder switching both layers to H264 and not VP8, both layers in H264 when the SFU does not list AV1;
  with `single` one AV1 layer at <= 31 fps with the
  dependency descriptor on every packet, at 11 or at the SFU's listed ID, one layer in
  H264 when the SFU does not list AV1, one layer whose AV1 encoder fails switching to H264 and not VP8; with `--av1-screencast-layers top`
  AV1 on the top layer only at <= 31 fps for custom and reference receivers, quality switches across H264 and AV1, the
  SFU not listing AV1, a failing AV1 encoder, ingress loss; and the switch off, encrypted, a camera).

## Further Context

When working in these areas, additional `CLAUDE.md` files load automatically:
- `submodules/TgVoipWebrtc/tgcalls/tools/cli/CLAUDE.md` — CLI test tool architecture (P2P/Reflector, Group), supported version matrix
- `submodules/TgVoipWebrtc/tgcalls/tools/go_sfu/CLAUDE.md` — Go SFU internals: build integration, bandwidth adaptation, transport-cc feedback, network simulation
- `submodules/TgVoipWebrtc/tgcalls/tgcalls/v2wasm/CLAUDE.md` — pump-boundary call core (native + WASM): the ABI, backends, `--wasm-core` usage, invariants
- `submodules/TgVoipWebrtc/CLAUDE.md` — tgcalls library internals: macOS/Linux build patches, SCTP signaling, InstanceV2CompatImpl, GroupInstanceCustomImpl/ReferenceImpl, video pitfalls, known issues

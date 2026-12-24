# Investigation: Feasibility of embedding OCR to read text in screen regions the accessibility tree cannot reach

## Summary
**Feasible, as an opt-in, host-side, region-based read tool — but the OCR engine is the small part.** The large part is that agents have no pixel path at all today: standalone MCP has no capture context and no capture-policy handoff (`src/host/main.c:1733-1790,2337-2341`). OCR depends on the pixel-acquisition half of **md-kdk8**; it does not depend on returning screenshot images, a still-image encoder, or `MD_PKT_SCREENSHOT`.

Per platform:
- **macOS — easy.** Apple Vision is in the OS, callable from the Objective-C the host already compiles, needs no bundled model, and sits under the 13.0 deployment floor. Measured here on a stored 800×200 UI crop: 53 ms in accurate mode with the main copy correct. Fast mode (19 ms) corrupts ordinary labels and should not be used.
- **Linux — moderate, with one real product problem.** No OS OCR exists, so an engine must be shipped (Tesseract is the baseline: about 10 MB with English data, in every distro). The harder issue is that PipeWire publishes no global output rectangle (`src/core/capture.c:382-388`), so an agent cannot turn an accessibility node's bounds into a crop. Region selection on Linux needs a different approach, untested so far.
- **Windows — hardest.** The built-in `Windows.Media.Ocr` is documented as requiring package identity, and metadesk ships a plain ARM64 WiX MSI with none (`packaging/windows/build-msi.ps1:83`). Either bundle Tesseract into the MSI or take on identity packaging.

Tesseract read the test crop visibly worse than Vision even at 2× upscale. That is one image through the CLI, not a verdict, but it is a quality risk to settle with a matched comparison before any Linux or Windows packaging work.

Follow-up tracked as **md-9in9** (depends on md-kdk8).

> **Re-scoped 2026-12-24 — see [Addendum](#addendum-is-host-side-ocr-worth-building-2026-12-24).** Host-side OCR is now **optional, and only after the image tool ships**. Most agent-driving models read text from images themselves, so fixing `metadesk_screenshot` to return a real region crop covers the common case. The phased plan under Recommendations is kept as reference for if OCR is later needed; it is not the current plan.

## Question Under Test
> How feasible would it be to embed an OCR tool that could read the text from screenshots of regions of text that aren't accessible through the platform's a11y tools?

Sub-questions:
1. **Prerequisite:** what must exist in metadesk before OCR can run at all (pixel acquisition for a region, on the MCP path and the stream path)?
2. **Engine choice:** platform-native OCR (Apple Vision, Windows.Media.Ocr) versus a bundled cross-platform engine (Tesseract, ONNX-based PaddleOCR/RapidOCR, others) versus a hybrid. Linux has no native OCR API.
3. **Build and packaging cost:** dependencies, binary and model size, licences, per-platform packaging (Flatpak, AppImage, deb/rpm/AUR, Homebrew, Windows/winget).
4. **Integration shape:** where OCR runs (host vs client), how results reach the agent (MCP tool returning text + bounding boxes; synthetic a11y nodes; stream packet), how a region is specified, coordinate mapping.
5. **Authorisation and privacy:** which grant covers reading pixels-as-text; capture consent; whether OCR text leaks more than the a11y tree does.
6. **Quality and performance:** accuracy on rendered UI text (small fonts, HiDPI, dark themes, non-Latin scripts), latency, CPU cost.

## Symptoms / Initial Observations (Phase 1)
- Prior investigation `docs/investigations/agent-capabilities-screenshot-audio-files-tty-2026-12-23.md` established that agents have **no working pixel path**: `metadesk_screenshot` is advertised over MCP but `src/core/input.c:593-594` is a success no-op; MCP mode has no capture pipeline (`src/host/main.c:1754-1756`); `MD_PKT_SCREENSHOT` has no production sender or receiver. Tracked as **md-kdk8**.
- Real capture backends exist for the video stream: PipeWire (Linux), ScreenCaptureKit (macOS), DXGI (Windows), behind `src/core/capture.{h,c}`. A host-local `metadesk-host capture-frame OUTPUT.raw` diagnostic already obtains one CPU frame (`src/host/capture_cli.c`).
- Docs already describe a "partial tree → tree + targeted screenshots" and "no tree → full screenshot fallback, vision model" tier (`docs/AGENT_API.md:236-237`, `docs/metadesk-spec.md:1004-1005`), and the spec positions metadesk as *not* a vision-model computer-use system (`docs/metadesk-spec.md:36`).
- The screenshot tool is gated on `agent|input`, not `video` (`src/core/mcp_tools.c:595-616`) — relevant to any pixel-derived feature.
- `MD_MCP_MAX_MESSAGE_SIZE` is 1 MiB (`src/core/mcp_server.h:100`). Later verified to be an **inbound request** limit only (`src/core/mcp_stdio.c:128`, `src/core/mcp_http.c:43`); there is no outbound cap, so an OCR tool must bound its own result.
- Build system is Meson; existing third-party deps include FFmpeg, OpenH264, cJSON, PipeWire, SDL.

## Initial Hypotheses
- H1: OCR is feasible but **blocked on md-kdk8** — a region pixel-capture path on the MCP host is the real prerequisite, and is most of the work.
- H2: A **hybrid engine** is the cheapest route: Apple Vision on macOS and Windows.Media.Ocr on Windows (zero bundle cost, good accuracy on UI text), with a bundled engine only on Linux.
- H3: Bundling **Tesseract** everywhere is simplest to reason about (one C API) but adds Leptonica + language data and gives weaker accuracy on small UI text than native or neural engines.
- H4: An **ONNX-based** engine (PaddleOCR/RapidOCR models) gives best cross-platform accuracy but adds ONNX Runtime (tens of MB) and model distribution — likely too heavy for the host binary; better as an optional downloaded component, mirroring the existing `--fetch-openh264` pattern.
- H5: Returning OCR results as **text + bounding boxes from an MCP tool** fits the existing text-only MCP surface better than returning images, and sidesteps the 1 MiB limit.
- H6: Running OCR **client-side or agent-side** on decoded video is an alternative that needs no host change, but is unavailable to MCP-only agents and suffers from H.264 compression artefacts.

## Background / Prior Research
Gathered by three explore agents on 2026-12-24 from web sources. Links are as reported by the agents; **none were independently re-fetched by the orchestrator**. Vendor API facts come from Apple/Microsoft documentation; accuracy and latency numbers come from small third-party write-ups and should be treated as indicative only — benchmark before committing.

### A. Platform-native OCR

| Platform | API | Min OS | Bundle cost | Boxes | Language data | Key limits |
|---|---|---|---|---|---|---|
| macOS | Vision `VNRecognizeTextRequest` (Objective-C callable) | 10.15 | None | Yes — line observations, word/char range boxes, confidence | OS-supplied | Normalised lower-left-origin coordinates; no direct `IOSurface` input (wrap via `CVPixelBufferCreateWithIOSurface`); language list varies by OS/revision |
| Windows | WinRT `Windows.Media.Ocr.OcrEngine` | Win10 10240 | None | Yes — per word, pixel rects; no confidence | Installed Windows OCR language capabilities | **Documented as supported on desktop only with package identity** (full MSIX, or sparse/external-location package on 19041+); runtime `MaxImageDimension` |
| Windows | Windows AI `TextRecognizer` | Win11 25H2 | App SDK + identity | Yes — polygons + confidence | OS-managed model | Copilot+ NPU only, no CPU fallback — not a general answer |
| Linux | None | — | Must bundle or depend on an engine | — | — | XDG portals provide capture only; Spectacle/OCRFeeder are apps wrapping Tesseract, not services |

- Apple Vision runs on-device, offline, with no OCR-specific entitlement; the Screen Recording permission applies to *obtaining* pixels, which metadesk's capture backend already handles. `.fast` vs `.accurate` recognition levels; no Apple-published latency figure found. Docs: <https://developer.apple.com/documentation/vision/vnrecognizetextrequest?language=objc>, <https://developer.apple.com/documentation/vision/recognizing-text-in-images>.
- Windows OCR docs: <https://learn.microsoft.com/en-us/uwp/api/windows.media.ocr>, identity for unpackaged apps: <https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/grant-identity-to-nonpackaged-apps>. Behaviour in an identity-free Win32 process was **not verified** — documented as unsupported, not confirmed to fail.
- Portal references: <https://flatpak.github.io/xdg-desktop-portal/docs/api-reference>.

### B. Embeddable open-source engines

| Engine | Licence (code / weights) | API | Approx. footprint | Boxes + confidence | Notes |
|---|---|---|---|---|---|
| Tesseract 5 + Leptonica | Apache-2.0 / Apache-2.0; Leptonica BSD-2 | Stable C API (`capi.h`), in-memory pixels | ~3.5 MB + ~2.8 MB libs (Debian installed); `tessdata_fast` eng ~3.9 MB, eng+deu+fra ~6.5 MB | Word and line boxes, confidence | In Debian, Fedora, Arch, Homebrew, vcpkg; easiest packaging. Needs ~2× upscaling for small UI text |
| PP-OCRv5 mobile + ONNX Runtime | Apache-2.0 / Apache-2.0; ORT MIT | ORT C API only — detection decode, crop, recognition decode are yours to write | ORT ~13 MB compressed / ~21 MB installed + ~12.7 MB models (det + English rec) | Line polygons + scores; no word boxes guaranteed | Better on busy frames and screenshots in reported tests; considerably more integration code |
| RapidOcrOnnx (C++ port) | Apache-2.0 | C++; needs ORT + OpenCV | Not verified | Region boxes + scores | Native port last released 2023 — stale |
| PP-OCR via ncnn | MIT port / BSD-3 ncnn | C++; ncnn + OpenCV + OpenMP | ncnn ~18 MB installed | Port-specific | Starting point, not a maintained ABI |
| OpenCV DNN + Zoo models | Apache-2.0 | C++ | DNN module ~5 MB + core/imgproc; models ~19 MB | Detector polygons; recogniser returns strings | Heavy dependency for this use |
| `ocrs` (Rust) | MIT/Apache code; **weights CC BY-SA 4.0** | No C ABI | ~12 MB models | Word/line geometry | Early preview, Latin only, share-alike weights — unsuitable |
| docTR, EasyOCR | Apache-2.0 | Python/PyTorch | Large | Yes | Python-only — unsuitable for a native host |

- Screenshot accuracy (small third-party tests, indicative only): one 32-screenshot English test reported Tesseract at 86.4% of words at 1×, 89.9% with 2× resize, 95.1% with resize + grayscale + `PSM 6`; PP-OCR small at 96.0% (1×) / 97.4% (2×) but only 67.4% on 1× terminal text. Another reported words-found on 60 app screenshots: PaddleOCR 98.5%, RapidOCR 98.4%, Tesseract 90.0%. Dark-theme inversion barely changed Tesseract. No Windows ClearType data.
- Latency: no matched warm in-process CPU benchmark was found for an ~800×200 crop vs a 1920×1080 frame. One UI-automation harness reported Tesseract CPU medians of 650 ms per region and 5.0 s per full frame. The cited harness suggests cropping reduces latency; interactivity and full-frame cost must be measured in the intended service.
- Tesseract docs: <https://tesseract-ocr.github.io/tessdoc/APIExample>, <https://tesseract-ocr.github.io/tessdoc/ImproveQuality.html>, <https://tesseract-ocr.github.io/tessdoc/Data-Files.html>. ONNX Runtime C API: <https://onnxruntime.ai/docs/get-started/with-c.html>.

### C. Prior art: accessibility tree + OCR in agent tools

- **Closest precedents:** Peekaboo and UseUI (macOS MCP servers) offer Apple Vision OCR as an **opt-in flag** on an accessibility observation (`see(ocr: true)`); OCR rows are confidence-scored and bounded, added alongside AX nodes, and **element tools refuse OCR rows** — acting on them requires an explicit coordinate action bound to that snapshot. screenpipe uses Apple Vision / Windows native OCR / Tesseract on Linux, accessibility-first with OCR fallback.
- **Always-on hybrid:** Microsoft UFO² runs UI Automation and OmniParser together and merges by geometry (UIA wins on overlap, IoU threshold 0.1), exposing one numbered control list.
- **No OCR at all:** Playwright MCP (a11y snapshot, optional vision mode), Windows-MCP, Anthropic's computer-use reference, OpenAI Operator — screenshots go to the model.
- **MCP result shape:** tool results may mix `text`, `image`, `audio`, `resource_link`, `resource` blocks; `structuredContent` is a sibling field validated against an optional `outputSchema`. Image block is `{"type":"image","data":"<base64>","mimeType":"image/png"}`. The spec sets **no image size limit**; clients and models do. Spec: <https://modelcontextprotocol.io/specification/2026-07-28/server/tools>.
- **Risks reported:** misreads and merged/split boxes on small or downscaled text; icons read as letters; OCR text is an **indirect prompt-injection surface**; OCR exposes anything *visible* (notifications, revealed passwords, unrelated windows) that the target's a11y tree would not, while a11y can expose offscreen text OCR cannot.
- **Evidence that it helps:** OmniParser reports ScreenSpot grounding rising from 16.2% (GPT-4V alone) to 68.7% with parsed boxes + local semantics — but that mixes OCR with icon descriptions. No clean OCR-only result for partially accessible desktop apps was found.

**Design lessons carried forward:** (1) a11y first, OCR opt-in per call; (2) run OCR on native-resolution pixels on the host, not on compressed video; (3) return text + boxes + confidence with an explicit coordinate space; (4) keep OCR results as observation-scoped, source-tagged text regions, not synthetic clickable nodes; (5) mark OCR text as untrusted; (6) gate on pixel-read authority.

## Investigator Findings
### Feasibility at `b249a0e`

**Feasible; not an engine-only change.** The shortest credible path is an opt-in, host-local region tool using Apple Vision first, then Tesseract with distro language data on Linux, and a separately qualified Windows backend. The shared prerequisite is **authorized capture with trustworthy frame geometry**, not a screenshot file or a wire image packet. Implementing that shared piece addresses the underlying gap in md-kdk8; shipping `metadesk_screenshot` first is not a technical dependency. Keep OCR at native resolution and return only bounded, source-tagged text and boxes.

| Claim | Verdict | Key evidence |
|---|---|---|
| P1 — MCP has no pixels | Confirmed | `src/host/main.c:1733–1790`: “MCP mode has no capture pipeline”; `src/core/mcp_bridge.h:48–77` has no capture provider. |
| P2 — composable one-shot, no crop | Partly | `src/host/capture_cli.c:14–50` has a reusable lifecycle, **not** a reusable in-memory helper; 5000 ms is for acquiring a frame **after** start, not an end-to-end deadline. |
| P3 — frame contract | Confirmed | `src/core/capture.h:31–64`: borrowed frame, device pixels, exact definition below. |
| P4 — backend storage/formats | Partly | PipeWire's DMA-BUF branch is dormant; SCK **requests BGRA**, and `gpu_handle = NULL`; DXGI is BGRA CPU, but composed/rotated frames need not use the mapped pitch directly (`capture_pipewire.c:795–817,881–903,1026`; `capture_screencapturekit.m:186–233,355–356`; `capture_dxgi.cpp:1328–1341,1435–1464`, all under `src/core/`). |
| P5 — scaling, crop/conversion and encoders | Partly | All three support downscale; reusable scale and existing encode conversions, **no general OCR crop or host still encoder** (`src/core/capture.h:90–98`, `capture.c:324–375`, `quality.c:83–101`, `encode.c:51–91`; test/packaging exceptions below). |
| P6 — output rectangle | Confirmed | `src/core/capture.c:382–388` rejects unset bounds; SCK and DXGI publish, PipeWire does not. |
| C1 — a11y bounds | Confirmed | `src/core/a11y.h:32–41`: signed `int x, y, w, h`; units are platform-specific, not a frame-pixel contract. |
| C2 — reuse input mapping | Partly | Point transforms exist in both directions (`src/core/input.c:224–239,515–535`); no rectangle API, no geometry from MCP fallback dimensions. |
| A1 — pixel-read grant | Confirmed | `src/core/session.h:28–35`: `MD_CAP_VIDEO` is the existing pixel authority; combine with `agent`, not `input`. |
| A2 — legacy callers get all bits | Confirmed | `src/core/mcp_server.h:60–64`: `MD_MCP_CALLER_ALL_CAPS UINT32_MAX`; also applies to static credentials and unauthenticated loopback, not to the live grant path. |
| A3 — capture flags reach MCP | Refuted if interpreted as applied to MCP | `src/host/main.c:2126–2183,2337–2341,2759–2791`: parsed upstream; none passed to `host_run_mcp`. Linux rejects `--capture-output` at parse time. |
| A4 — lock spans handler | Confirmed | `src/core/mcp_server.c:406–427`: `dispatch_mu` covers `dispatch_message`, including the call at :247–248. |
| B1 — platform deps and language support | Confirmed | `meson.build:375–449`: Objective-C ARC and Apple frameworks already used; no WinRT indicators in `src/`. |
| B2 — Windows ARM64 MSI | Confirmed | `packaging/windows/build-msi.ps1:83`: `build -arch arm64`; winget template `InstallerType: wix`, `Architecture: arm64`. No package identity configured. |
| B3 — macOS 13.0 and bundled host | Confirmed | `packaging/macos/build-app.sh:33–34,84`; host-launched capture uses the **responsible host identity**, not the Manager (`docs/manager-macos.md:218–224`). |
| B4 — Linux package split | Partly | Flatpaks are client and manager+client; **AppImage is client only**; native deb/rpm/AUR producer trees have host, and **OCI also has host** (`packaging/linux/produce.py:128`; manifests below). |
| B5 — OpenH264 explicit-fetch precedent | Confirmed | `src/core/encode_openh264_fetch.c:325–369`, `encode_openh264.c:74–118`; a distribution pattern, not an OCR dependency. |
| B6 — license compatibility | Confirmed in principle | `LICENSE:1–13`; `THIRD_PARTY_NOTICES.md:3–6,86–92,185–197` already preserves separate permissive licenses. Actual builds and weights need artifact-specific review. |
| M1 — read-tool result shapes and 1 MiB | Partly | Current tools emit text; handler-supplied image blocks can pass through; no first-class `structuredContent` contract. 1 MiB is a **request** limit at the server transports, not a universal result limit (`src/core/mcp_server.c:64–74,244–277`, `mcp_stdio.c:128–138`, `mcp_http.c:794–812`). |

### Pixels and geometry

- **P1–P2.** `host_run_mcp` creates `md_a11y_create()` and optionally `md_input_create(&input_cfg)`; its bridge config contains `.a11y = a11y, .input = input`, not an image source (`src/host/main.c:1733–1790`; `src/core/mcp_bridge.h:48–77`). `case MD_ACTION_SCREENSHOT: return 0; /* handled at session level */` remains a no-op (`src/core/input.c:593–594`); see the prior investigation for the full screenshot tool and packet trace. The local diagnostic uses `target_fps = 1`, `show_cursor = true`, optional display, `md_capture_create` → `md_capture_start` → `md_capture_get_frame(capture, &frame, 5000)` → require `MD_BUF_CPU`, data and size → `fwrite(frame.data, 1, frame.data_size, file)` → release on all acquired-frame paths → destroy (`src/host/capture_cli.c:14–50`). It does not crop, encode, carry remote consent, provide stride metadata inside the file, or bound consent/start to five seconds; reuse the HAL lifecycle, not the CLI/file I/O.
- **P3.** `src/core/capture.h:31–64`: `MdCapturePixFmt` values in order (0–4) are `MD_PIX_CAPTURE_BGRX`, `MD_PIX_CAPTURE_BGRA`, `MD_PIX_CAPTURE_RGBX`, `MD_PIX_CAPTURE_RGBA`, `MD_PIX_CAPTURE_NV12` (semi-planar 4:2:0); `MdBufferType` values (0–2) are `MD_BUF_CPU`, `MD_BUF_DMABUF`, `MD_BUF_GPU`. The frame is borrowed until `release_frame()`, release before acquiring another; concurrent stop waits for borrowed frames per the header contract. Neither data nor handles are transferred to the caller. Dimensions are delivered device pixels, including Retina backing pixels, not desktop points. Exact struct:

```c
typedef struct {
    uint32_t          width;
    uint32_t          height;
    uint32_t          stride;        /* bytes per row for the first (or only) plane  */
    MdCapturePixFmt   format;
    MdBufferType      buf_type;
    int               dmabuf_fd;     /* valid when buf_type == MD_BUF_DMABUF         */
    uint8_t          *data;          /* valid when buf_type == MD_BUF_CPU             */
    void             *gpu_handle;    /* valid when buf_type == MD_BUF_GPU             */
    size_t            data_size;     /* total mapped / accessible buffer size         */
    uint64_t          timestamp_ns;  /* capture time on md_capture_clock_ns()'s clock;
                                        non-decreasing, never after delivery      */
    uint32_t          seq;           /* monotonic frame sequence number               */
} MdFrame;
```

- **P4–P6, Linux.** PipeWire offers packed `BGRx/RGBx/RGBA/BGRA` (default BGRx, no NV12), and builds `data_type = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)`; DMA-BUF is conditional and `pw->prefer_dmabuf = false` in startup (`src/core/capture_pipewire.c:795–817,1026,1187–1204`). Actual negotiated buffers are CPU-accessible; `frame.data = (uint8_t *)d->data + d->chunk->offset`, `data_size = d->chunk->size`; the dormant DMA-BUF path would expose an fd with `data = NULL` (:851–903). `pw_scale_frame` scales on acquisition into a CPU scratch buffer when capped (:1239–1273). No write to `output_rect` in this backend, hence no global mapping through `md_capture_get_output_rect`; the portal-selected stream is not a guaranteed full desktop with origin (0,0).
- **P4–P6, macOS.** SCK sizes the stream from native backing pixels and fits the cap; `config.pixelFormat = kCVPixelFormatType_32BGRA` (`src/core/capture_screencapturekit.m:336–360,593–608`). It reads `CMSampleBufferGetImageBuffer`, locks it read-only, and exports base address, bytes per row and size with `MD_BUF_CPU`, `.gpu_handle = NULL`; the handler also recognizes RGBA and the two bi-planar NV12 types, not a promise of NV12 negotiation or public per-plane addresses (:174–233). The retained sample and `held_pixel_buf` stay private and release unlocks them (:242–260,699–718). **No CVPixelBuffer or IOSurface is reachable from `MdFrame`.** A Vision adapter can wrap an owned BGRA crop as a `CGImage` or use a deliberate lifetime-safe native-buffer extension later; don't cast `data`. `CGDisplayBounds` supplies global points; `ctx->output_rect = sck->pending_rect` on frame delivery matches reconfigured geometry (:593–605,655,689).
- **P4–P6, Windows.** DXGI uses `DXGI_FORMAT_B8G8R8A8_UNORM`; `CopyResource(o.staging, o.scaler.target)` after GPU scaling where used; maps staging with `D3D11_MAP_READ` (read/write for direct cursor compositing), saving `mapped.pData` / `mapped.RowPitch` (`src/core/capture_dxgi.cpp:812–842,971,1094,1300–1341`). The caller sees CPU BGRA, using staging pitch for the direct map or the output canvas stride where rotation/composition is needed, with `data_size = (size_t)stride * st->height`; release unmaps (:1420–1471). The backend publishes the physical desktop rectangle from `r.left/top/right/bottom`, including virtual-desktop bounding rect for `all` (:812–842; `src/core/capture.h:101–112`). Adjacent monitors/gaps and rotation aren't equivalent to a primary-monitor screenshot.
- **P5, shared helpers.** Both zero caps mean native; one zero side is unbounded, aspect preserved, no upscale (`src/core/capture.h:90–98`). `md_capture_scale_frame` is packed four-byte box downscale, not a crop utility (`src/core/capture.c:324–375`); `quality.c:83–101` also uses `NV12Scale`; `encode.c:51–91` has private libyuv NV12 conversion. No generic stride-aware region extractor or production host PNG/JPEG encode path found. Minimal FFmpeg profiles select H.264 decoder/parser and profile encoders (`packaging/ffmpeg/build-minimal-lgpl.sh:46–51`, `profile-encoders.sh`); distro FFmpeg may have additional codecs. `src/macos_manager/test_host_qr.m:12–16` uses ImageIO PNG for a test, and `packaging/windows/VALIDATION.md:51` lists a libjpeg DLL in the dependency closure; neither wires still encoding into the host. OCR needs no still encoder.
- **C1.** `int x, y, w, h; /* bounding box (screen coordinates) */` is serialized unmodified (`src/core/a11y.h:38`, `a11y.c:432–437`). macOS copies integer-cast AX `CGPoint`/`CGSize` (`a11y_axui.m:364–376`): desktop points, top-left of main display, possibly negative on other displays; SCK frame dimensions are backing pixels (`capture.h:101–110`). Windows reads `get_CachedBoundingRectangle` (`a11y_uia.cpp:769–773`), documented as physical screen pixels only under DPI awareness (:14–23); `md_win_dpi_process_init()` runs in host `main` (`src/host/main.c:2008`). Linux copies `ATSPI_COORD_TYPE_SCREEN` extents as returned (`a11y_atspi.c:185–194`); this is provider screen space, **not** a proven physical-pixel or portal-source-origin mapping. Even GTK4/X11 has cases without useful screen coordinates (`a11y_atspi.c:1105–1108`).
- **C2.** `md_input_map_to_output` is **frame → desktop**: clamp frame point, then `output_x + x * output_width / screen_width` (and Y). `action_point_to_frame` is the private inverse for clicks: subtract output origin, reject off-output, scale to frame (`src/core/input.c:224–239,515–549`). Both pass through when geometry is missing. Stream startup copies output bounds into `MdInputConfig` (`src/host/main.c:2904–2910`); stream synchronization rejects mismatched output geometry for older input (`src/host/capture_sync.c:232–255`). MCP fallback `1920u × 1080u` (`src/core/input.h:22–24`, `src/host/main.c:1753–1760`) is **not** measured geometry. Reuse the affine math, not click clamping or identity fallback: use same-frame output origin/size, validate a half-open region with checked arithmetic, floor starts/ceil ends, reject out-of-scope rectangles (or explicitly disclose clipping), map OCR boxes back with crop offset and scale, and flip Vision's normalized Y. On PipeWire start with an explicitly frame-relative rectangle bound to the consented source/geometry generation; don't accept desktop/node bounds without a verified mapping. A node ID selector can be added later where bounds and snapshot association are trustworthy.

### Authorization, consent and the MCP contract

`src/core/session.h:28–35`:

```c
typedef enum {
    MD_CAP_VIDEO = (1 << 0),
    MD_CAP_AGENT = (1 << 1),
    MD_CAP_INPUT = (1 << 2),
    MD_CAP_MONITOR = (1 << 3),
    MD_CAP_CLIPBOARD = (1 << 4),
} MdCapability;
```

- **A1–A2.** OCR is derived from pixels: `VIDEO | AGENT` is the natural minimum in the existing vocabulary. `missing = tool->required_caps & ~caller_caps` is checked before the call, and listing filters by grant (`src/core/mcp_server.c:159–175,219–248`). `#define MD_MCP_CALLER_ALL_CAPS UINT32_MAX` means adding a bit **alone will not protect legacy principals**, even a new OCR-specific bit. Stdio uses `md_mcp_server_handle_message_with_sink` (`src/core/mcp_stdio.c:163–170` → `mcp_server.c:430–435`); HTTP `authenticate` assigns full caps for no-credential loopback, a valid bearer token, and the static npub set; the live authorizer must supply `agent` and returns its actual caps, fails closed on unknown (`src/core/mcp_http.c:491–501,525–578,897–900`). Require a separate host-side default-off policy and explicit pixel authorization for each eligible transport/principal, including an explicit choice for local stdio. Do not confer OCR automatically on old loopback/bearer/static configurations. OS permission only authorizes the capture process, not the MCP principal.
- **A3.** `--no-capture` sets `do_capture = false`; `--capture-unattended` sets Linux unattended policy (≤10 s portal budget, no auto-forget); `--capture-consent-timeout-ms` accepts 1–180000; `--capture-forget-on-stall` enables restore-token removal only when not unattended; `--capture-output` selects macOS/Windows display (rejected on Linux, portal chooses); `--capture-max-size` accepts `WxH`, each 0 (unbounded) or 64–16384, not both zero (`src/host/main.c:1599–1606,2126–2183`, `src/core/capture.h:70–98`, `capture.c:80`). Stream capture applies `while (do_capture)` and `.no_interaction = managed` plus these options (`src/host/main.c:2759–2791`); the MCP call has no capture args (:2337–2341). No remote request should trigger a consent prompt; require local setup or explicitly authorized capture, honor no-capture/revocation/lock, and discard queued data on invalidation. On Linux `unattended` is a budget, not a no-dialog guarantee; `pw_start` returns `MD_CAPTURE_INTERACTION_REQUIRED` without starting a portal session when `no_interaction` is set, even with a restore token; a headless request cannot assume a prompt-free new portal connection (`src/core/capture_pipewire.c:1114–1126`).
- **A4.** `pthread_mutex_lock(&server->dispatch_mu)` → `dispatch_message(...)` → unlock (`src/core/mcp_server.c:406–427`); `tool->handler(...)` and the response run inside that call (:244–277). Other requests sharing this server wait. Sending the work to a worker **and waiting inside the handler** still blocks dispatch. Use bounded pre-authorized capture, an owned crop (not a borrowed frame during recognition), a small queue and busy/deadline/cancellation handling; if synchronous operation cannot meet the lock budget, split request/result sink ownership or use an explicit asynchronous job contract. Recheck authorization and observation generation before publishing; never log/export raw pixels or OCR strings as diagnostics by default. OCR can reveal notifications, unrelated overlays and visible secrets outside the intended app; it cannot read offscreen content and the text may itself be prompt injection. Treat boxes as untrusted observation data, never synthetic actionable accessibility nodes.
- **M1.** `READ_TOOL` sets a nonzero `read_kind`; registration selects `build_read_schema`, `read_tool_handler`, and **agent-only** for all existing reads (`src/core/mcp_tools.c:522–568,595–616`). A new OCR entry needs schema validation, OCR context/read dispatch or a dedicated handler, an explicit per-tool cap mask and separate availability/policy gating independent of input readiness. `MdMcpToolHandlerFn` returns a cJSON **content array** (`src/core/mcp_server.h:35–57`); existing read handlers use `make_text_content` (`mcp_tools.c:515–520`). The server attaches it verbatim with `cJSON_AddItemToObject(result, "content", content)`, so a correctly built image block is serializable, but no production tool emits it. It has no first-class `structuredContent`/`outputSchema` wiring; `result_metadata(result, userdata)` can technically inject a sibling but is not a typed per-invocation structured-result contract (`mcp_server.c:159–178,244–277`). A minimal result can be one text item containing serialized JSON: `source: ocr`, observation/frame ID and timestamp, coordinate space/display, requested or effective region, and ordered `text`, `bbox`, optional confidence per line, plus truncation. Cap input bytes, region pixels, line count and serialized output regardless of format. `MD_MCP_MAX_MESSAGE_SIZE` is 1 MiB (`mcp_server.h:100`); stdio caps inbound newline buffering (`mcp_stdio.c:120–138,163–170`), HTTP rejects oversized incoming `Content-Length` with 413 (`mcp_http.c:794–812`), and direct server dispatch does not enforce it; `send_json` calls the sink with `strlen(json)` (`mcp_server.c:64–74,401–420`). The proxy separately bounds forwarded POSTs at 1 MiB and its buffered HTTP response at 8 MiB (`src/host/mcp_proxy.c:56,213,394–407`). Text avoids base64 overhead, not all response limits.

### Build, packaging and engines

- **B1.** `meson.build:49–56,375–449` uses `host_machine` OS branches, `dependency()` / `find_library()`, per-platform HAL sources, Linux PipeWire/AT-SPI and optional libei (`required : get_option('portal_input')`), Darwin `add_languages('objc', required : true)` with `-fobjc-arc` and private SCK/CoreGraphics/AppKit/CoreMedia/CoreVideo/ApplicationServices frameworks, and Windows C++ DXGI/UIA/SendInput with native D3D/COM libraries. Host sources link the shared implementation (`meson.build:950–974`); keep OCR host-only if possible so viewers need not carry it. `meson_options.txt:3–17,28–30` illustrates feature, boolean and combo knobs. Searches of `src/` for `winrt`, `Windows.Foundation`, `RoInitialize`, `cppwinrt` found no references; UIA `CoInitializeEx` (`src/core/a11y_uia.cpp:838`) is not WinRT precedent.
- **B2.** `packaging/windows/build-msi.ps1:83–84` invokes WiX `build -arch arm64`; `Metadesk.wxs:28` targets `metadesk-host.exe`; `winget/ChrisDaley.Metadesk.installer.yaml:3–11` says `InstallerType: wix`, `Architecture: arm64`. `build-arm64.sh:2,14,70` and `README.md:50–52` use native MSYS2 CLANGARM64, not MSVC. The x64 WiX CLI runs emulated on ARM64; native x64 is a separate unqualified lane (`README.md:155–156,248–255`), not a second shipped MSI architecture. No AppxManifest, MSIX/sparse identity setup or package-identity initialization found in the inspected Windows packaging/source. Under the vendor support rule in Background A, **Windows.Media.Ocr is not a supported drop-in for this installer as authored**. This is not a runtime failure reproduced on Windows. A native route needs package identity plus toolchain/WinRT projection, apartment, `SoftwareBitmap`, installed language and size-limit qualification. A Tesseract build under the existing MSI avoids the identity requirement but adds native dependencies and models.
- **B3.** `packaging/macos/build-app.sh:33–34,84` fixes the 13.0 floor and feeds host/client into the app; `packaging/README.md:17` distinguishes `Metadesk.app` (host/client) and Manager app (manager/client). Cask `packaging/homebrew/metadesk.rb.in:31–32,47–48` links CLI binaries into the installed app and does not register the background agent. The opt-in `packaging/macos/dev.metadesk.host.plist:5–6` selects `Contents/Resources/metadesk-host-agent --managed`; the launcher executes `../MacOS/metadesk-host` (`metadesk-host-agent:4`). `docs/manager-macos.md:218–224` says grant access to the “responsible host identity, not the manager”; managed SCK preflights and refuses if not permitted (`src/core/capture_screencapturekit.m:557ff`, `macos_permissions.h:10`). Actual TCC attribution depends on launch path/signing (terminal/CLI versus managed bundle), not the cask symlink or a fixed Manager ID. Stable signed helper/TCC identity still needs qualification (`packaging/macos/README.md:195–202`). Vision uses an existing framework-capable toolchain, no bundled weights on this route (Background A); benchmark did not exercise TCC.
- **B4.** Flatpak manifests say `"command": "metadesk-client"` and `"command": "metadesk-manager"` (`packaging/flatpak/org.metadesk.{Client,Manager}.json:6`); `build-product.sh:21–29` installs client, plus manager only in manager variant. AppImage stages `('bin/metadesk-client', 'libexec/metadesk/verify-codecs', 'libexec/metadesk/decode-smoke')` and `exec`s the client (`packaging/appimage/assemble.py:45,93`), **no Manager**. Linux native producer selects `['metadesk-host', 'metadesk-client']` and OCI `['metadesk-host']` (`packaging/linux/produce.py:128`); OCI needs a separate analysis of device/session/portal availability, not just a binary. Debian build list contains `libavcodec-dev libavutil-dev ... libpipewire-0.3-dev` (`packaging/linux/debian/build-packages.txt:2`); `build-deb.sh:75–84` calculates `Depends` with shlib tooling and `Recommends: pipewire, xdg-desktop-portal`. RPM `BuildRequires` for libavcodec/libavutil and PipeWire pkg-config, automatic link dependencies plus `Recommends: pipewire xdg-desktop-portal`, and `/usr/bin/metadesk-host` (`packaging/linux/rpm/metadesk.spec:23–25,44–49,100–108`). AUR `depends=('bzip2' 'ffmpeg' 'sdl2' 'pipewire' …)` and copies the produced native tree (`packaging/linux/aur/PKGBUILD:13–14,25–36`); publication is not implied by the template. Use native runtime library and language-data packages when available; no new dependency is necessary in client-only Flatpak/AppImage for host OCR. OCI would need explicit closure/weight handling if enabled.
- **B5.** Explicit `--fetch-openh264` dispatches pre-start (`src/host/main.c:1999–2001`). `md_openh264_fetch` prints and flushes the full license before networking, selects platform/arch-specific pinned Cisco artifact and **decompressed binary** SHA-256, retrieves HTTPS without redirects, bounds decompress and checks digest, then installs via private staged file/atomic replacement (`src/core/encode_openh264_fetch.c:30–90,135–197,250–315,325–369`). Paths are `$XDG_CACHE_HOME` or `$HOME/.cache`, `$HOME/Library/Caches`, `%LOCALAPPDATA%`, all under `metadesk/openh264`; resolver uses absolute explicit path if given, otherwise tries system name then cache; `dlopen(..., RTLD_NOW | RTLD_LOCAL)` or `LoadLibraryExW` (`src/core/encode_openh264.c:19–26,74–118`). Model-data analogue: explicit local acquisition/admin action, version/license/digest pin for the exact weights, private data directory and atomic install, offline packages where available; no hidden download from `tools/call` and no `dlopen` for data itself.
- **B6.** Metadesk is MIT (`LICENSE:1–13`); its notice says “Dependencies are not relicensed by that file” (`THIRD_PARTY_NOTICES.md:3–6`) and calls for upstream license/copyright texts, NOTICE/PATENTS where applicable and transitive inventory (:86–92). Apache-2.0 Tesseract, BSD-2 Leptonica and MIT ORT can coexist with that approach; retain upstream terms and required notices, attribution, and any modification notices, and separately pin/review data/model licenses and dependencies. RPM already declares a mixed license aggregate and ships notices (`packaging/linux/rpm/metadesk.spec:17,100–105`). Not an audit of unbuilt packages. Approximate footprint from Background B, not measured here: Tesseract + Leptonica ~6.3 MB installed plus English fast data ~3.9 MB; ORT ~21 MB installed plus mobile detector/English recognizer ~12.7 MB, before extra languages or transitive closure. Apple Vision has no added model payload; Windows native OCR would use OS languages, but installer/qualification cost dominates. Start with region-level Tesseract quality evidence before paying for a neural runtime, pre/postprocessing and weights; neither a cross-platform accuracy ranking nor a mandatory 2× setting follows from the evidence.

### Empirical check — one machine, one stored image

Apple M4 Max; macOS 27.0.1 (`26A434`). Input `site/assets/shots/identity.png`, 990×890, and top-left-coordinate crop `[190,50,800,200]`. One discarded run then five measured runs per row; report median wall clock and last run's line count. Vision revision 3, `en-US`, in-process, request creation/perform + text/box extraction, excludes PNG decode and crop. Tesseract 5.5.3 / Leptonica 1.87.0, `eng --psm 11` sparse text, one thread (`OMP_THREAD_LIMIT=1`); 2× CoreGraphics high-quality interpolation; CLI wall time includes process startup, PNG loading, recognition and TSV emission, excludes scaling and TSV parsing. “Lines” are Vision observations vs nonempty Tesseract TSV line groups; fragmentation inflates the latter. Boxes are `[x,y,w,h]`: normalized **lower-left** in Vision rows, top-left **input pixels at that row's scale** in Tesseract rows. Visually checked against the original PNG; examples, not character/word error rates.

| Engine / input | Input px | Lines | Median ms | Sample text + box | Visible discrepancy |
|---|---:|---:|---:|---|---|
| Vision fast full | 990×890 | 30 | 57.13 | `Metade5k` `[.088,.963,.066,.012]` | `Metadesk`, `Access` → `Acce55`; mangled small gray copy. |
| Vision accurate full | 990×890 | 32 | 118.45 | `Signer Accounts` `[.317,.867,.123,.022]` | Icon noise like `09 Relays`; tiny `nip55l` badge distorted. |
| Vision fast crop | 800×200 | 5 | 18.93 | `Srnoke Account` `[.175,.280,.116,.055]` | `Smoke Account`; missed tiny badge and mangled gray copy. |
| Vision accurate crop | 800×200 | 6 | 53.26 | `Smoke Account` `[.172,.270,.123,.070]` | Main copy intact; tiny `nip55l` read as `nip551`. |
| Tesseract full 1× | 990×890 | 63 | 240.66 | `Signer Accounts` `[316,101,117,13]` | Banner split into `… avai` + `lable`; gray copy heavily fragmented. |
| Tesseract full 2× | 1980×1780 | 52 | 403.91 | `Assign a client account in Identity before managed connections become available` `[626,134,1184,28]` | Banner repaired, but gray copy still fragmented, title-bar icon `Cc`. |
| Tesseract crop 1× | 800×200 | 6 | 107.43 | `‘Smoke Account` `[140,133,93,11]` | Spurious quote; banner reported as `ee`, tiny badge garbled. |
| Tesseract crop 2× | 1600×400 | 6 | 141.34 | `Smoke Account` `[280,266,187,22]` | Cleaner label, but banner still `Se eee` and tiny badge misread. |

Accurate Vision gave the best visible result on this crop; fast Vision saved time but corrupted readable UI labels. Smaller input reduced latency in both engines on this fixture. Tesseract 2× helped some lines, not all; the clipped-left banner area in the crop, sparse layout mode and CLI overhead are confounders. No end-to-end capture timing, process CPU time, or memory measurement. Scratch directory deleted; no live screen acquisition, package install or model fetch.

### Effort breakdown for a minimal host-side `metadesk_ocr` region tool

Relative sizes: **S** localized adapter/test, **M** multiple interfaces and failure paths, **L** lifecycle/security/installer change requiring platform qualification. These are work items, not calendar estimates.

| Scope | Size | Concrete work and main risk |
|---|---|---|
| Shared capture, ownership and policy | **L** | Update `src/host/main.c` (`host_run_mcp`, option forwarding; optionally capture-thread hook), `src/core/mcp_bridge.{h,c}` and tool context to inject a bounded, consent-aware crop provider. Reuse `md_capture_create/start/get_frame/release_frame/destroy`, not the CLI, and never add a second borrower to the same live capture; if reusing the stream, copy authorized ROI on its owning thread before H.264 and before any per-session downscale. If the backend itself is capped, lost detail cannot be recovered: use native capture before stream sizing, or separate explicitly authorized native capture if supported. Policy includes default-off opt-in, explicit eligible MCP principals, both `agent` and `video`, no prompting on remote call, no-capture, lock/revocation, time/depth/pixel limits and cleanup. Biggest cross-platform risk: consent, buffer ownership and revocation races. |
| Shared MCP/geometry/results | **M** (+ **L** if dispatch/sink redesign needed) | `src/core/mcp_tools.c` (`READ_TOOL`/schema/handler/mask), `mcp_tools.h`, and new host-region helper: frame/desktop coordinate modes, versioned geometry, checked clipped-or-rejected crop, stride/format normalization to owned storage, bounded observation JSON with text and boxes. Use current text wrapper for v1; change `mcp_server.{h,c}` only for a typed sibling or asynchronous dispatch, never hold a borrowed frame or assume the dispatch lock is free. Add `tests/test_mcp.c` synthetic frame/denied-call/no-input/oversize/revoke/concurrent cases plus conversion tests. Risk: wrong-screen pixels or unbounded latency silently exposed as success. |
| macOS engine and installed check | **S** adapter / **M** qualification | Add an ARC Objective-C Vision adapter (e.g. `src/host/ocr_vision.m`) and private Vision framework dependency in `meson.build`; construct `CGImage` for owned crop, normalize boxes, run with explicit recognition language/level. `capture_screencapturekit.m` need not change for BGRA v1; a borrowed native-buffer API would be extra work. Verify Retina/negative-origin/mode changes, installed CLI and managed host launch/TCC, minimum OS; attribution and screen-consent lifecycle are riskiest, not calling Vision. |
| Linux capture, engine and native packages | **M** engine/packaging / **L** if global-node geometry is required | Add host Tesseract adapter / `meson_options.txt` feature and dependencies for Tesseract + Leptonica, packed channel/stride conversion, explicit installed language-data selection, serialized/reusable engine state and optional measured preprocessing. `capture_pipewire.c` already supplies CPU frames; use portal-consented stream-local regions for v1 and verify restore/revoke/lock behavior across compositor sessions. Adjust `packaging/linux/{debian,rpm,aur}` and OCI profile only if enabled; no host dependency in Flatpak/AppImage. Portal/output geometry and AT-SPI interoperability are the critical risks; don't invent a global origin. |
| Windows MSI-compatible engine | **M** adapter reuse / **M–L** native package closure | Reuse the Tesseract adapter with DXGI BGRA/stride and physical geometry; add native CLANGARM64 dependency pins/staging/license and language-data handling in `packaging/windows/{build-arm64.sh,stage.py,runtime-licenses.json}` and installed tests. Exercise direct and composed frames, mixed DPI/rotation/lock/device loss; do not claim x64 parity. Riskiest item is producing a reproducible ARM64 runtime and model closure with present toolchain, not sending BGRA to OCR. |
| Windows native alternative | **L** | New C++/WinRT or supported WinRT adapter, Meson/toolchain and app-identity packaging, worker apartment initialization, `SoftwareBitmap` and OCR language/dimension handling. Qualify package registration, launch, upgrade/uninstall and ARM64 on supported Windows versions; no claim of drop-in MSI parity. If native is mandatory, prove package identity and on-device OCR under the installed host before integrating the tool. |

**H1–H6 disposition.** **H1 supported with a qualification:** authorized region capture is the main prerequisite; md-kdk8 is the underlying gap, not a requirement to deliver screenshot images first. **H2 partly refuted:** Vision looks cheapest on macOS and a hybrid remains sensible, but zero-package-cost Windows native OCR is not supported by the shipped MSI configuration. **H3 partly supported:** Tesseract gives one C API and an MSI-compatible route at a real dependency/data cost; this one mostly Latin fixture favors Vision accurate over the tested CLI settings, not a universal ranking. **H4 conditional:** ORT is a larger optional-engine candidate; best accuracy, performance and footprint for this product are not proven, and model fetch is an optional distribution mechanism, not a requirement. **H5 supported with correction:** bounded text and boxes fit the current wire without returning images; there is no universal 1 MiB outbound server cap. **H6 conditional:** viewer already receives and decodes `MD_PKT_VIDEO_FRAME` (`src/client/main.c:2415–2443`), so a local OCR consumer could avoid host changes for an already video-authorized viewer, but still needs a client/agent ingestion path and geometry; MCP-only agents cannot use it. Compression/downscale can lose small-glyph detail; no measured penalty here. A stream packet or synthetic a11y nodes buys little for v1 and adds protocol/semantics work.

**Evidence limits.** Source/manifests establish wiring in this checkout, not that every artifact is published or each platform/device path works. The pre-existing vendor and engine research above was not refreshed/downloaded. Screenshots here are static, light-theme, mostly English: no live capture/permission/revocation tests, no Windows or Linux runtime, no live mixed-DPI/Wayland geometry qualification, no high-DPI/compressed/dark/non-Latin corpus, and no ONNX or bundled dependency/size test. Engine medians are not service latency targets. Follow-up qualification should use matched captures with ground truth, per-language text and box accuracy, capture-to-result and concurrent-call latency, resource usage and denied/no-prompt paths; read-only investigation changed no implementation.

## Investigation Log

### Phase 1 — Triage
**Hypothesis:** Feasibility turns on facts outside the repo (engines, OS APIs, licences) as much as inside it.
**Findings:** Report created; H1–H6 formed from the prior investigation's result that no pixel path exists.
**Conclusion:** External research required before `context_builder`.

### Phase 1.5 — External research (three explore agents)
**Findings:** See `## Background / Prior Research`. Key facts: Apple Vision is Objective-C callable from 10.15 with no bundle cost; `Windows.Media.Ocr` is documented as needing package identity; Linux has no OS OCR service; Tesseract is the lightest embeddable engine with a C API; ONNX-based PP-OCR is roughly 34 MB and needs hand-written pre/post-processing; closest prior art (Peekaboo, UseUI) offers OCR as an opt-in flag and refuses to treat OCR rows as actionable elements.
**Evidence limits:** Links were not re-fetched by the orchestrator; accuracy and latency figures come from small third-party tests.
**Conclusion:** Used as candidate-selection input, not as proof.

### Phase 2 — Context builder + first Oracle pass
**Findings:** 45 files selected across capture, MCP, a11y geometry, session grants, Meson, and all packaging targets. Oracle verdict: feasible; first milestone is an authorised region-capture service for standalone MCP rather than an engine.
**Conclusion:** Claims handed to the pair for verification.

### Phase 3 — Pair investigator
**Findings:** See `## Investigator Findings` — per-claim verdict table, measurements, effort breakdown. Corrections to the first pass: PipeWire already negotiates CPU buffers only (no readback work); the `CVPixelBuffer` is not reachable from `MdFrame`; capture flags do not reach MCP; 1 MiB is inbound-only; Windows is ARM64 MSI only; AppImage is client-only and an OCI image also carries the host.
**Conclusion:** Confirmed with corrections.

### Phase 4 — Orchestrator spot-checks
**Evidence (re-read/re-searched independently):**
- `src/core/mcp_server.h:64` `#define MD_MCP_CALLER_ALL_CAPS UINT32_MAX`; assigned at `src/core/mcp_server.c:435` (stdio) and `src/core/mcp_http.c:540,570` (loopback/bearer, static allow-list).
- `src/core/mcp_server.c:409,426` — `dispatch_mu` locked and unlocked around dispatch.
- `src/core/capture.c:382-388` — `md_capture_get_output_rect` returns -1 when the rect is unset; `output_rect =` is assigned only at `capture_screencapturekit.m:655,689` and `capture_dxgi.cpp:841`. No assignment in `capture_pipewire.c`.
- `src/core/capture_pipewire.c:1026` `pw->prefer_dmabuf = false;` and `src/core/capture_screencapturekit.m:356` `config.pixelFormat = kCVPixelFormatType_32BGRA;`.
- `packaging/windows/build-msi.ps1:83` `build -arch arm64`; winget yaml `InstallerType: wix`, `Architecture: arm64`; no `AppxManifest`/`msix` match under `packaging/windows`.
- `packaging/macos/build-app.sh:33` `MACOSX_DEPLOYMENT_TARGET=13.0`; `packaging/linux/produce.py:128` host in native and OCI modes.
**Conclusion:** Confirmed.

### Phase 4 — Oracle synthesis
**Questions:** overall verdict and phasing; whether the Tesseract result changes the recommendation; how much missing Linux geometry undermines the use case; whether holding the dispatch lock is acceptable; the riskiest unknown.
**Conclusion:** Folded into the sections below. Numeric gates it proposed (95% string recovery, 200 ms under dispatch) are proposals, not measurements.

## Conclusions

### Verdict by hypothesis
| Hypothesis | Disposition |
|---|---|
| H1 — blocked on a pixel path | **Supported.** Capture lifecycle, ownership, policy and geometry are the largest work item (sized L); the Vision adapter is the smallest (S). Only the acquisition half of md-kdk8 is a prerequisite. |
| H2 — native on macOS and Windows, bundled on Linux | **Half right.** True for macOS. Not for Windows as shipped: no package identity. Identity-free activation was not tested, only documented as unsupported. |
| H3 — Tesseract everywhere is simplest | **One API, not one distribution story,** and visibly weaker than Vision on the one crop measured. Baseline for Linux and candidate for the Windows MSI; not the macOS default. |
| H4 — ONNX too heavy to bundle | **Conditional.** About 34 MB plus hand-written detection/recognition glue. Justified only if a matched comparison shows Tesseract misses the quality bar. |
| H5 — return text + boxes over MCP | **Supported.** Fits the existing text content path with no protocol change. The tool must bound its own output. |
| H6 — client-side OCR on decoded video | **Only for a video-authorised viewer.** Useless to an MCP-only agent, and loses small glyphs to downscaling and H.264. |

### What makes this harder than "link an OCR library"
1. **No pixels in MCP mode.** `host_run_mcp` builds a11y and input contexts only; `MdMcpBridgeConfig` has no capture provider (`src/core/mcp_bridge.h:48-77`). None of the `--capture-*` policy flags are passed to it.
2. **No crop helper.** `MdFrame` is a borrowed, stride-padded CPU buffer (`src/core/capture.h:31-64`); the repo has a downscaler but no region extractor. The frame must be copied to an owned crop and released before inference.
3. **Three coordinate systems.** macOS a11y bounds are desktop points while frames are backing pixels; Windows UIA is physical pixels under DPI awareness; Linux AT-SPI extents are unverified against the portal source and missing on some toolkits (`src/core/a11y_atspi.c:1105-1108`).
4. **Authorisation is not just a capability bit.** The right bit exists (`MD_CAP_VIDEO`), but stdio, unauthenticated loopback, bearer-token and static allow-list callers are all handed every bit. Adding `video` to the tool's mask restricts none of them. A separate default-off host opt-in is required.
5. **Capture consent cannot be triggered by a remote call.** On Linux `no_interaction` refuses to start ScreenCast even with a restore token (`src/core/capture_pipewire.c:1114-1126`). Capture must be established locally, ahead of any tool call.
6. **One dispatch lock.** A tool handler runs under `dispatch_mu`, so OCR time blocks every other MCP caller on that server.

### What is genuinely easy
- All three capture backends already deliver CPU-readable packed BGRA/BGRx frames; no GPU readback is needed.
- Objective-C with ARC and Apple frameworks are already in the build (`meson.build:375-449`); adding Vision is a framework dependency and one adapter file.
- Host OCR dependencies stay out of the Flatpak and AppImage, which ship no host.
- MIT project licence with an existing third-party notices process accommodates Apache-2.0, BSD-2 and MIT dependencies.

### Privacy and safety
OCR reads whatever is visible in the region: notifications, revealed passwords, unrelated overlapping windows — content the target application's accessibility tree would never expose. Recognised text is also an indirect prompt-injection channel. Results should go only to the requesting principal, be labelled untrusted, stay out of logs, resources, subscriptions and tree deltas, and never become clickable element IDs.

### Riskiest unknown
Whether an MCP-only agent on Linux can select a useful region at all, given it has neither pixels nor a desktop-to-frame transform. If it cannot, Linux needs a "read the whole locally consented source and return boxes" mode with its own opt-in and pixel budget, or Linux OCR is deferred.

## Recommendations

| Phase | Work | Proves | Deferred |
|---|---|---|---|
| **0 — Honest contract + two cheap experiments** | Mark the screenshot fallback as planned in `docs/AGENT_API.md:55,172,236-237` and `docs/metadesk-spec.md:953-955,1004-1005`; make `src/core/input.c:593-594` fail loudly (md-kdk8). Run the Linux region-selection experiment and the engine comparison below. | Whether Linux region OCR is usable; whether Tesseract is good enough. | Any new tool or dependency. |
| **1 — Pixel acquisition for MCP** | Give `host_run_mcp` (`src/host/main.c:1733-1790`) a capture context and forward capture policy; add a capture provider to `MdMcpBridgeConfig` (`src/core/mcp_bridge.h:48-77`); write a stride-aware crop-to-owned-buffer helper beside `md_capture_scale_frame` (`src/core/capture.c:324-375`); add a default-off host opt-in for MCP pixel reads. | An authorised owned crop with source and geometry metadata, independent of streaming and input; denied, disabled and stale requests yield no pixels; no remote call opens a consent prompt. | Image replies, PNG/JPEG encoding, `MD_PKT_SCREENSHOT`. |
| **2 — One working OCR path: macOS** | Host-only Objective-C Vision adapter (accurate level) taking a `CGImage` built from the owned BGRA crop; `metadesk_ocr` read tool in `src/core/mcp_tools.c:522-568` requiring `agent|video`, not `input`; result is one text item of JSON with lines, boxes in top-left frame pixels, confidence, source and frame identity, truncation flag. Local stdio only. | Text and box correctness on Retina and secondary displays; bounded time under the dispatch lock; Screen Recording permission under the real launch identities. | Synthetic a11y nodes, coordinate click actions, HTTP exposure, always-on scanning. |
| **3 — Expand on evidence** | Linux with the engine and region UX chosen in Phase 0, plus deb/rpm/AUR dependencies and language data; Tesseract inside the Windows ARM64 MSI; HTTP only after per-principal policy and concurrency safeguards. | Installed-artifact operation offline on each platform. | `Windows.Media.Ocr` until an identity-bearing install exists; x64; automatic model downloads; a stream packet. |

**Experiment A — Tesseract vs PP-OCR (no metadesk code).** On one Linux CPU, run in-process Tesseract and a pinned CPU PP-OCR pipeline over 30–50 ground-truthed UI crops: small low-contrast labels, clipped banners, terminals, dark themes, HiDPI, any launch scripts. Tune Tesseract page-segmentation mode and 1× vs 2× on a subset, freeze, then score held-out crops for exact string recovery, false text, box overlap, warm p95, cold start and peak memory. Suggested gate (a proposal, not a measured target): keep Tesseract at ≥95% exact recovery of readable task-critical strings; switch to ONNX only if Tesseract misses that and PP-OCR clears it with a clear margin on small text.

**Experiment B — Linux region selection.** On one Wayland desktop, stage an app with an accessible label beside custom-rendered text. Locally select the narrowest source the portal offers and grab a frame with the existing `capture-frame` diagnostic. Give an evaluator only the a11y tree and the source dimensions, and compare "guess a rectangle" against "one whole-source OCR result with boxes". Include a wide source with an unrelated overlay as the negative case.

**Dispatch lock.** Acceptable for a low-volume stdio v1 if OCR work under `dispatch_mu` has a hard deadline (suggested 200 ms), one job in flight, and a `busy`/timeout error rather than a queue. Shared HTTP needs admission control ahead of the lock or an asynchronous result contract.

## Addendum: is host-side OCR worth building? (2026-12-24)

Two follow-up questions from the owner changed the recommendation. This section is reasoning over the evidence above; no new code reading or measurement was done for it.

### 1. How much value is left if the model can read images itself?
Little, for the common case. The models typically used to drive desktop agents are multimodal and read text from screenshots natively. (No count of models was gathered; this is a general observation, not a survey.) For those agents, a working `metadesk_screenshot` that returns a native-resolution region crop is sufficient.

An image tool also removes the two hardest problems identified in this report:
- **Linux region selection.** An agent that can see the frame can choose its own regions, so the missing PipeWire output rectangle stops being a blocker.
- **Engine packaging.** No Tesseract on Linux, and no package-identity or bundling question on Windows.

What host-side OCR would still add:
- Support for text-only models, and for MCP clients that drop or downscale image results.
- Lower token cost for agents that poll.
- Pixel-accurate bounding boxes, where a model reading an image only estimates positions.
- Protection against small text being lost to client-side downscaling — mostly addressed by native-resolution region crops anyway.

These are real but niche.

Cost comparison: the image tool needs the same host pixel path, crop helper, opt-in and consent handling (Phase 1 above), plus a still-image encoder the host does not have today. That is less than an OCR engine on three platforms. Use PNG rather than JPEG, since JPEG degrades small text.

### 2. Could OCR run on the client side, with the host only sending an image?
Yes, and it is a better design than host-side OCR. "Client" here means the agent's side of MCP, not the video viewer (H6 still stands for the viewer).
- **In the agent's own stack.** Once the tool returns an image, any agent can run whatever OCR it likes. Nothing is required from metadesk.
- **In `mcp-proxy`.** That subcommand runs on the agent's machine and relays tool results, so it could OCR an image result and attach the text. The engine then follows the agent's machine: an agent on a Mac gets Apple Vision even when the host is Linux or Windows. **Unverified:** how the proxy handles image results was not checked beyond its 8 MiB buffered-response limit (`src/host/mcp_proxy.c:56,213,394-407`).

Trade-offs: the host still needs the pixel path, the encoder and the same authorisation work; pixels leave the host rather than only text, so more is disclosed; an agent machine running Linux still needs a bundled engine.

### Revised recommendation
1. Fix **md-kdk8** properly: region crop, PNG, real MCP image result, gated on `video` with the default-off host opt-in. This is Phase 1 above plus an encoder.
2. Stop there and see whether anyone needs text instead of pixels.
3. If they do, add OCR on the agent side — in `mcp-proxy` — or as a macOS-only host convenience, since Apple Vision is the one cheap host case.

Experiments A and B above are deferred with the OCR work; neither is needed for the image tool. **md-9in9** has been re-scoped to match (optional, P4, after md-kdk8).

## Preventive Measures
- **Test delivered observations, not registration.** Existing `tests/test_mcp.c` cases cover list membership and grant refusal only. New tests should prove denied calls never reach capture, `agent|video` works without input, stale geometry and revocation suppress results, and failures never report success — the md-kdk8 failure mode.
- **Treat geometry as a release gate.** Cover padded rows, channel order, overflowing and out-of-bounds rectangles, Retina, negative origins, rotation, capped frames, and missing Linux geometry.
- **Keep OCR host-private.** Link the engine into `metadesk-host`, not the shared core, and check that the client-only Flatpak and AppImage closures do not grow.
- **Benchmark before believing.** The accuracy and latency numbers in this report are from one machine and one image, or from third-party write-ups. Decide engines on a matched corpus.
- **No hidden downloads, no success stubs.** If models are ever fetched, follow the OpenH264 precedent (`src/core/encode_openh264_fetch.c:325-369`): explicit local action, licence shown first, pinned digests, atomic private install. A missing engine or language pack is an error, not an empty result.

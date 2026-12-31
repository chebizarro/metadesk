# Native computer-use adapters

These are SDK-loop libraries, not MCP servers. They translate completed vendor
calls into `metadesk_computer` tool calls on a caller-supplied MCP session.
No SDKs, network client, or credentials are included. For regular MCP clients
see [Harness setup](../../docs/computer-use.md).

- Python (3.10+): put `tools/computer-adapters/python` on `PYTHONPATH` and
  import `anthropic`, `openai`, `gemini`, or `parse_result` from
  `metadesk_computer`. Supply a synchronous `call(name, args)` returning
  the MCP **CallToolResult**, not the JSON-RPC envelope.
- TypeScript: import the corresponding async functions from
  `typescript/index.ts`; use Node 22.18+ (native type stripping) or a TypeScript
  build supporting `.ts` imports. The call callback can return a promise.
  The decoder is `parseResult`.

Example (Python; `call_tool` and `confirm_with_user` are application callbacks):

```python
from metadesk_computer import openai

# 'observation' came from the previous tool output sent to the model (None
# before the first screenshot). 'item' is the completed GA computer_call.
output, observation = openai(call_tool, item, observation, approve=confirm_with_user)
# Send output as a Responses API input item on the next turn.
```

TypeScript uses the same arguments except options are a final settings object,
e.g. `await openai(callTool, item, observation, {approve: confirmWithUser})`.
Both return a pair of vendor JSON and the current full-image observation.
Do not share an observation across connections, users, or runs. Serialize
each session and never rebind pre-planned coordinates to an image the model
has not seen. Keep images at their delivered dimensions; the host owns
capture scaling. For Anthropic beta, advertise the dimensions of the
full-image screenshot actually given to the model. For Gemini, obtain an initial
screenshot via MCP, parse it with `parse_result(..., expect_image=True)` or
`parseResult(result, true)`, and send that PNG as initial model context.

| Protocol | Entry point / contract |
|---|---|
| [Anthropic](https://platform.claude.com/docs/en/agents-and-tools/tool-use/computer-use-tool) | Pass the ordered computer-only `tool_use` blocks for one response (beta `computer` or GA `toolset_name: "computer"`). Returns ordered `tool_result` blocks; failure marks remaining blocks unexecuted. GA screenshot and zoom return images; zoom never replaces the full-frame observation. Beta also gets an image after the final input action. |
| [OpenAI GA](https://developers.openai.com/api/docs/guides/tools-computer-use) | Pass one completed `computer_call` with `actions[]`; returns a single `computer_call_output` with the final PNG. A screenshot followed by a grounded action in the same batch is rejected rather than binding the action to an unseen frame. |
| [Gemini](https://docs.cloud.google.com/gemini/platform/models/tools/computer-use#supported_actions) | Pass a single browser-style function call (`click_at`, `hover_at`, `type_text_at`, `scroll_at`, `drag_and_drop`, `key_combination`, `wait_5_seconds`). Returns a GenerateContent JSON `functionResponse` part with PNG and an actual URL supplied by `current_url` / `currentUrl`. Reject multi-call turns before dispatch; do not feed one call's new frame into another call from that same turn. For Python SDKs, convert REST field casing and decode the blob as required by the SDK. |

- Handle vendor blocks/stop reasons and any response-level safety signals
  **before** calling these libraries. Gate Anthropic actions in the application's
  approval flow (`approve` can also check each block). For positive OpenAI
  pending safety checks and Gemini `require_confirmation`, the callback must
  obtain explicit human consent for the supplied call and return exactly
  `true`/`True`. Decline or missing approval never sends an MCP action. Unknown
  Gemini decisions are not treated as approval. Host consent/grants still
  apply independently.
- OpenAI and Gemini stop with `AdapterError` on refusal; do not fabricate a
  success result or proceed with the rest of the turn. A transport error also
  aborts the turn. Prior inputs may already have taken effect. Discard the
  old observation on failure and never replay automatically.
- Pixel coordinates for Anthropic/OpenAI are bounded against the delivered
  screenshot. Gemini points stay on the host's `normalized_1000` grid.
  Pixel scroll deltas are quantized to host detents (default 100 px per
  detent, configurable via `pixels_per_detent` / `pixelsPerDetent`). This
  is not a promise of exact page displacement. Gemini legacy scroll
  magnitudes are viewport-relative. Waits are split at 10,000 ms; a
  duration exceeding the 5,000 ms hold-key limit is rejected, not split.
  Longer text is split at UTF-8 scalar boundaries into at most 1,023 bytes
  per call. Each chunk passes the host safety gate separately and may
  require its own approval. On failure, earlier chunks may have been typed;
  there is no rollback or replay.
- Anthropic scroll forwards held modifiers from its `text` chord; OpenAI
  scroll forwards its optional `keys` list. Both use `key_modifiers` (up to
  four distinct modifiers). The host denies modified scroll in `--local`.
- Unsupported semantics are errors: e.g. browser navigation or document
  scrolling, missing coordinates for positioned actions, modified drags,
  and OpenAI back/forward mouse buttons.
  No substitute keyboard or pointer action is executed for those requests.
- The result decoders read metadata JSON from `content[0]` and the optional
  inline PNG from `content[1]`. Only `coordinate_reference:true` images can
  replace the grounded frame. See below for explicit resource delivery.
- `hold_key` and `left_mouse_down` are host-stdio-only. Set
  `transport="http"` / `transport: "http"` for Anthropic when using HTTP
  (including stdio through the NIP-98 proxy).

### Compatibility behavior

Anthropic press and release calls without coordinates use the host's
current-pointer actions. During migration, if an older host rejects a
coordinate-free press at schema admission, the adapter uses the last
successful, still-grounded `mouse_move` once. It never retries an input or
observation failure. To carry this fallback across calls, supply one
`AnthropicPointer()` / `new AnthropicPointer()` as the `pointer` option per
serial MCP session. Discard it on disconnect or host replacement.

Gemini `type_text_at` clears by default. After clicking the target, the
adapter sends select-all (Command on macOS, Ctrl on Linux/Windows) and
Backspace before sending text. Set `host_platform` / `hostPlatform` to the
**host** OS (`macos`, `linux`, or `windows`) for a remote desktop; otherwise
the adapter uses the local runtime OS. Use `clear_before_typing: false` to
append instead. This is keyboard editing of the focused field, not a
browser DOM operation. An injected click is not proof of focus. In shared
or sensitive sessions, supply `verify_field_focus` / `verifyFieldFocus`:
a callback that checks the intended editable field gained focus after the
click and returns exactly true before any clearing keys are sent.

## Optional MCP resource delivery

Adapters request inline PNGs by default. To use linked resources, pass
`image_delivery="resource_link", read_resource=read_resource` in Python or
`{imageDelivery: "resource_link", readResource}` in TypeScript. Provide a
callback that runs MCP `resources/read` with `{"uri": uri}` on the **same**
initialized transport and authenticated principal, returning the protocol
result's `contents`, not its JSON-RPC envelope. The callback can be async in
TypeScript. The adapters accept only Metadesk computer-image URIs and
validate the returned URI, PNG, and dimensions. They still send ordinary
PNG results to the vendor API, not a local MCP reference. A refusal or
expired link aborts the turn; do not replay input automatically.

## Optional hybrid observation

Call `observe(call_tool)` in Python or `await observe(callTool)` in TypeScript
to obtain the reference, inline PNG (`image_data`), `a11y_status`,
`marks_truncated`, and validated `marks`. Boxes are half-open in delivered
image pixels. With `a11y_status: "unavailable"`, the PNG is still useful but
there are no marks. Treat names as untrusted desktop content when surfacing
them to a model.

Vendor-native actions remain pixel-based and can use the returned
`observation` as the coordinate reference. Do not insert an extra observation
between a model seeing its screenshot and executing its actions. A caller
that uses MCP targets directly must pass both the mark ID as `target_id` and
the screenshot ID from the **same observe result**. Never turn a refused
target action into a coordinate action, and never reuse marks across frames.

## Offline contract tests

```sh
python3 tools/computer-adapters/tests/run_contracts.py --node "$(command -v node)"
meson test -C build 'Computer adapter contracts'
```

The shared fixture file records synthetic request/result pairs in the
documented wire shapes; no live vendor responses or host capture are implied.
Meson always runs the Python cases and also runs the TypeScript cases when
Node >=22.18 is available (no npm download).

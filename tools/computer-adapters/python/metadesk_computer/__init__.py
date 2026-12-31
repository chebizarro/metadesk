"""Translate completed vendor calls on a single authenticated MCP session."""
import json
import math
import sys
from copy import deepcopy
from dataclasses import dataclass

from .result import AdapterError, HybridObservation, Observation, parse_observe_result, parse_result

_DIRECTIONS = ("up", "down", "left", "right")
_CLICKS = ("left_click", "right_click", "middle_click", "double_click", "triple_click")
_ALIASES = dict(escape="esc", control="ctrl", option="alt", cmd="super",
                command="super", meta="super", arrowup="up", arrowdown="down",
                arrowleft="left", arrowright="right", page_up="pageup", page_down="pagedown")
_ALIASES["return"] = "enter"


def _object(value):
    if not isinstance(value, dict):
        raise AdapterError("Expected an object")
    return value


def _fields(value, allowed=""):
    if set(value) - set(allowed.split()):
        raise AdapterError("Unsupported action fields")


def _int(value, minimum, maximum):
    if type(value) is not int or not minimum <= value <= maximum:
        raise AdapterError("Integer outside supported range")
    return value


def _string(value, limit=1023):
    if not isinstance(value, str) or not value or "\0" in value or len(value.encode()) > limit:
        raise AdapterError("Invalid string")
    return value


def _type_commands(text):
    if not isinstance(text, str) or not text or "\0" in text:
        raise AdapterError("Invalid string")
    try:
        utf8 = text.encode()
    except UnicodeEncodeError as exc:
        raise AdapterError("Invalid UTF-8 text") from exc
    result, start = [], 0
    while start < len(utf8):
        end = min(start + 1023, len(utf8))
        while end < len(utf8) and utf8[end] & 0xC0 == 0x80:
            end -= 1
        result.append(dict(action="type", text=utf8[start:end].decode()))
        start = end
    return result


def _empty_keys(value):
    return value is None or value == []


@dataclass
class AnthropicPointer:
    """Optional fallback state owned by one serial MCP session, never shared."""

    observation: Observation | None = None
    coordinate: tuple[int, int] | None = None

    def clear(self):
        self.observation = self.coordinate = None


_NO_POINTER = "Host does not support coordinate-free left_mouse_down; move the pointer first"

def _keys(values, limit=8):
    if not isinstance(values, list) or not 1 <= len(values) <= limit:
        raise AdapterError("Unsupported key count")
    names = [_string(v, 64).lower() for v in values]
    return [_ALIASES.get(v, v) for v in names]


def _modifiers(values):
    names = _keys(values, 4)
    names = ["l" + v if v in ("ctrl", "shift", "alt", "super") else v for v in names]
    if (len(set(names)) != len(names) or
            any(v not in ("lctrl", "rctrl", "lshift", "rshift", "lalt", "ralt", "lsuper", "rsuper")
                for v in names)):
        raise AdapterError("Unsupported held modifier")
    return names


def _wait(ms):
    ms = _int(ms, 1, 300_000)
    return [{"action": "wait", "duration_ms": min(10_000, ms - start)}
            for start in range(0, ms, 10_000)]


def _ms(seconds):
    if type(seconds) not in (int, float) or not 0 < seconds <= 300:
        raise AdapterError("Duration must be in (0, 300] seconds")
    return math.floor(seconds * 1000 + 0.5)


def _point(value, shot, normalized=False, edge=False):
    if shot is None:
        raise AdapterError("Coordinate requires the screenshot seen by the model")
    if not isinstance(value, list) or len(value) != 2:
        raise AdapterError("Expected a pair of coordinates")
    w, h = (999, 999) if normalized else (shot.width - 1 + edge, shot.height - 1 + edge)
    return [_int(value[0], 0, w), _int(value[1], 0, h)]


def _ground(action, shot, value, normalized=False):
    point = _point(value, shot, normalized)
    return dict(action=action, screenshot_id=shot.screenshot_id, coordinate=point,
                **({"coordinate_space": "normalized_1000"} if normalized else {}))


def _xy(value):
    return [_object(value).get("x"), value.get("y")]


def _detents(px, pixels_per_detent):
    px = _int(px, -2147483647, 2147483647)
    ratio = _int(pixels_per_detent, 1, 1000)
    count = (abs(px) + ratio // 2) // ratio
    return _int((-1 if px < 0 else 1) * max(1, count) if px else 0, -120, 120)


def _anthropic(action, args, shot, ga):
    if action == "left_mouse_down" and "coordinate" not in args:
        _fields(args)
        cmd = dict(action=action)
    elif action in _CLICKS or action in ("mouse_move", "left_mouse_down"):
        _fields(args, "coordinate text" if action in _CLICKS else "coordinate")
        cmd = _ground(action, shot, args.get("coordinate"))
        if "text" in args:
            cmd["key_modifiers"] = _modifiers(_string(args["text"]).split("+"))
    elif action == "left_click_drag":
        _fields(args, "coordinate start_coordinate")
        cmd = _ground(action, shot, args.get("coordinate"))
        cmd["start_coordinate"] = _point(args.get("start_coordinate"), shot)
    elif action == "scroll":
        _fields(args, "coordinate scroll_direction scroll_amount text")
        if args.get("text") not in (None, ""):
            raise AdapterError("Modified Anthropic scroll is unsupported by Metadesk")
        cmd = _ground(action, shot, args.get("coordinate"))
        direction = args.get("scroll_direction")
        if direction not in _DIRECTIONS:
            raise AdapterError("Invalid scroll direction")
        cmd.update(scroll_direction=direction, scroll_amount=_int(args.get("scroll_amount"), 1, 120))
    elif action == "zoom":
        _fields(args, "region")
        region = args.get("region")
        if not isinstance(region, list) or len(region) != 4:
            raise AdapterError("Expected a zoom region")
        start = _point(region[:2], shot)
        end = _point(region[2:], shot, edge=True)
        if end[0] <= start[0] or end[1] <= start[1]:
            raise AdapterError("Empty zoom region")
        cmd = dict(action=action, screenshot_id=shot.screenshot_id, region=start + end)
    elif action == "type":
        _fields(args, "text")
        return _type_commands(args.get("text"))
    elif action in ("key", "hold_key"):
        _fields(args, "text duration" if action == "hold_key" else "text repeat" if ga else "text")
        keys = _keys(_string(args.get("text")).split("+"), 1 if action == "hold_key" else 8)
        cmd = (dict(action=action, key=keys[0], duration_ms=_int(_ms(args.get("duration")), 1, 5000))
               if action == "hold_key" else
               dict(action=action, keys=keys, repeat=_int(args.get("repeat", 1), 1, 10)))
    elif action == "wait":
        _fields(args, "duration")
        return _wait(_ms(args.get("duration")))
    elif action in ("screenshot", "cursor_position", "left_mouse_up"):
        _fields(args)
        cmd = dict(action=action)
    else:
        raise AdapterError("Unsupported Anthropic action")
    return [cmd]


def _openai(args, shot, ratio):
    args = _object(args).copy()
    action = args.pop("type", None)
    if action in ("click", "double_click", "move"):
        _fields(args, {"click": "x y button keys", "double_click": "x y keys", "move": "x y keys"}[action])
        if action == "click":
            button = args.get("button", "left")
            if button not in ("left", "right", "wheel"):
                raise AdapterError("Unsupported mouse button")
            action = "middle_click" if button == "wheel" else button + "_click"
        cmd = _ground("mouse_move" if action == "move" else action, shot, _xy(args))
        if not _empty_keys(args.get("keys")):
            if action == "move":
                raise AdapterError("Modified mouse move is unsupported")
            cmd["key_modifiers"] = _modifiers(args["keys"])
    elif action == "drag":
        _fields(args, "path keys")
        path = args.get("path")
        if not isinstance(path, list) or not 2 <= len(path) <= 64 or not _empty_keys(args.get("keys")):
            raise AdapterError("Unsupported drag path or modifiers")
        points = [_point(_xy(p), shot) for p in path]
        cmd = dict(action="left_click_drag", path=points, screenshot_id=shot.screenshot_id)
    elif action == "scroll":
        _fields(args, "x y scroll_x scroll_y keys")
        if not _empty_keys(args.get("keys")):
            raise AdapterError("Modified scroll is unsupported")
        cmd = _ground(action, shot, _xy(args))
        dx, dy = _detents(args.get("scroll_x"), ratio), -_detents(args.get("scroll_y"), ratio)
        if not (dx or dy):
            raise AdapterError("Empty scroll")
        cmd.update(dx=dx, dy=dy)
    elif action == "keypress":
        _fields(args, "keys")
        cmd = dict(action="key", keys=_keys(args.get("keys")))
    elif action == "type":
        _fields(args, "text")
        return _type_commands(args.get("text"))
    elif action == "wait":
        _fields(args, "duration_ms")
        return _wait(args.get("duration_ms", 1000))
    elif action == "screenshot":
        _fields(args)
        cmd = dict(action=action)
    else:
        raise AdapterError("Unsupported OpenAI action")
    return [cmd]


def _gemini(name, args, shot, ratio, host_platform):
    if name in ("click_at", "hover_at", "type_text_at", "scroll_at"):
        extras = {"type_text_at": " text press_enter clear_before_typing",
                  "scroll_at": " direction magnitude"}.get(name, "")
        _fields(args, "x y" + extras)
        action = {"click_at": "left_click", "hover_at": "mouse_move",
                  "type_text_at": "left_click", "scroll_at": "scroll"}[name]
        cmd = _ground(action, shot, _xy(args), True)
        if name == "type_text_at":
            clear, enter = args.get("clear_before_typing", True), args.get("press_enter", True)
            if type(clear) is not bool:
                raise AdapterError("Invalid clear_before_typing")
            if type(enter) is not bool:
                raise AdapterError("Invalid press_enter")
            typing = _type_commands(args.get("text"))
            commands = [cmd]
            if clear:
                platform = sys.platform if host_platform is None else host_platform
                if platform in ("darwin", "macos"):
                    modifier = "super"
                elif platform in ("win32", "windows", "linux"):
                    modifier = "ctrl"
                else:
                    raise AdapterError("Specify the host platform for Gemini field clearing")
                commands.extend([dict(action="key", keys=[modifier, "a"]),
                                 dict(action="key", keys=["backspace"])])
            return commands + typing + ([dict(action="key", keys=["enter"])] if enter else [])
        if name == "scroll_at":
            direction = args.get("direction")
            if direction not in _DIRECTIONS:
                raise AdapterError("Invalid scroll direction")
            # Gemini legacy magnitude is a fraction of the displayed
            # viewport along the scroll axis, in thousandths.
            extent = shot.height if direction in ("up", "down") else shot.width
            px = (_int(args.get("magnitude", 800), 1, 999) * extent + 500) // 1000
            cmd.update(scroll_direction=direction, scroll_amount=_detents(max(1, px), ratio))
    elif name == "drag_and_drop":
        _fields(args, "x y destination_x destination_y")
        cmd = _ground("left_click_drag", shot, [args.get("destination_x"), args.get("destination_y")], True)
        cmd["start_coordinate"] = _point(_xy(args), shot, True)
    elif name == "key_combination":
        _fields(args, "keys")
        cmd = dict(action="key", keys=_keys(_string(args.get("keys")).split("+")))
    elif name == "wait_5_seconds":
        _fields(args)
        return _wait(5000)
    else:
        raise AdapterError("Unsupported Gemini action")
    return [cmd]


def _delivery(mode, read_resource):
    if mode not in ("inline", "resource_link"):
        raise AdapterError("Unsupported image delivery")
    if mode == "resource_link" and not callable(read_resource):
        raise AdapterError("Image resource link requires MCP resources/read")
    return mode


def _capture(call, commands, shot, final_image, max_long_edge, image_delivery, read_resource):
    """Run serially; intermediate writes must not replace the grounded frame."""
    for i, cmd in enumerate(commands):
        image = cmd["action"] in ("screenshot", "zoom") or (
            final_image and i == len(commands) - 1)
        if cmd["action"] not in ("screenshot", "zoom", "cursor_position"):
            cmd["screenshot_after"] = image
        if image:
            cmd.update(max_long_edge=max_long_edge, image_delivery=image_delivery)
        meta, new_shot, data = parse_result(call("metadesk_computer", cmd), expect_image=image,
                                            coordinate_reference=cmd["action"] != "zoom", read_resource=read_resource)
        if new_shot and cmd["action"] != "zoom":
            shot = new_shot
    return meta, shot, data


def _approve(callback, request):
    if callback is None or callback(deepcopy(request)) is not True:
        raise AdapterError("Human confirmation is required")


def anthropic(call, blocks, observation=None, *, approve=None, max_long_edge=1280, transport="stdio",
              image_delivery="inline", read_resource=None, pointer=None):
    """Return (tool_result blocks, observation). Stops at the first failure."""
    edge = _int(max_long_edge, 320, 1568)
    _delivery(image_delivery, read_resource)
    if transport not in ("stdio", "http"):
        raise AdapterError("Unknown MCP transport")
    results, failed = [], False
    grounded = observation
    pointer = AnthropicPointer() if pointer is None else pointer
    for i, block in enumerate(blocks):
        block = _object(block)
        result = dict(type="tool_result", tool_use_id=_string(block.get("id")))
        try:
            if failed:
                raise AdapterError("Not executed: an earlier computer action in this turn failed.")
            args = _object(block.get("input")).copy()
            if block.get("type") != "tool_use":
                raise AdapterError("Expected an Anthropic tool_use block")
            ga = block.get("toolset_name") == "computer"
            if ga:
                action = block.get("name")
            elif "toolset_name" not in block and block.get("name") == "computer":
                action = args.pop("action", None)
            else:
                raise AdapterError("Not an Anthropic computer tool")
            if transport == "http" and action in ("hold_key", "left_mouse_down"):
                raise AdapterError("Action requires host stdio")
            commands = _anthropic(_string(action), args, grounded, ga)
            if any("screenshot_id" in cmd for cmd in commands) and observation is not grounded:
                raise AdapterError("Screenshot precedes a grounded action in the same batch")
            if approve is not None:
                _approve(approve, block)
            final_image = not ga and action != "cursor_position" and i == len(blocks) - 1
            old = observation
            def execute(steps):
                return _capture(call, steps, old, final_image, edge, image_delivery, read_resource)
            try:
                meta, observation, data = execute(commands)
            except AdapterError as exc:
                if not (action == "left_mouse_down" and "coordinate" not in args
                        and exc.admission_invalid_args):
                    raise
                # Older hosts reject this shape before injection. No retry for
                # any input/capture failure, including explicit injection:none.
                if (grounded is None or old != grounded or pointer.observation != grounded
                        or pointer.coordinate is None):
                    raise AdapterError(_NO_POINTER) from exc
                meta, observation, data = execute([
                    _ground(action, grounded, list(pointer.coordinate))])
            # A move and its optional post-action screenshot use one host-
            # fenced capture generation. Equal dimensions then preserve the
            # full-frame mapping; never carry this state across other captures.
            if (action == "mouse_move" and meta["injection"] == "submitted" and observation
                    and (grounded.width, grounded.height) == (observation.width, observation.height)):
                pointer.observation = observation
                pointer.coordinate = tuple(commands[0]["coordinate"])
            elif action not in ("wait", "key", "type", "hold_key", "zoom", "cursor_position", "left_mouse_up") or old != observation:
                pointer.clear()
            if data:
                result["content"] = [dict(type="image", source=dict(type="base64", media_type="image/png", data=data))]
            elif action == "cursor_position":
                result["content"] = json.dumps(_point(meta.get("coordinate"), observation), separators=(",", ":"))
            else:
                result["content"] = "OK"
        except AdapterError as exc:
            failed = True
            pointer.clear()
            observation = None
            result.update(content=str(exc), is_error=True)
        except Exception:
            pointer.clear()
            raise
        results.append(result)
    return results, observation


def openai(call, item, observation=None, *, approve=None, max_long_edge=1280, pixels_per_detent=100,
           image_delivery="inline", read_resource=None):
    """Return (computer_call_output, observation). A refusal raises AdapterError."""
    edge = _int(max_long_edge, 320, 1568)
    _delivery(image_delivery, read_resource)
    item = _object(item)
    if item.get("type") != "computer_call" or item.get("status", "completed") != "completed":
        raise AdapterError("Expected a completed OpenAI computer_call")
    call_id = _string(item.get("call_id"), 64)
    actions = item.get("actions")
    if not isinstance(actions, list) or not actions:
        raise AdapterError("Expected OpenAI GA actions[]")
    commands = [cmd for action in actions for cmd in _openai(action, observation, pixels_per_detent)]
    # A full capture invalidates the old frame; never rebase pre-planned points
    # onto unseen pixels (and never silently omit the explicit capture).
    captured = False
    for cmd in commands:
        if captured and "screenshot_id" in cmd:
            raise AdapterError("Screenshot precedes a grounded action in the same batch")
        captured |= cmd["action"] == "screenshot"
    checks = item.get("pending_safety_checks", [])
    if not isinstance(checks, list):
        raise AdapterError("Invalid OpenAI safety checks")
    checks = deepcopy(checks)
    ids = set()
    for check in checks:
        check_id = _string(_object(check).get("id"))
        if check_id in ids or any(check.get(k) is not None and not isinstance(check[k], str)
                                  for k in ("code", "message")):
            raise AdapterError("Invalid OpenAI safety checks")
        ids.add(check_id)
    if checks:
        _approve(approve, item)
    _, observation, data = _capture(call, commands, observation, True, edge, image_delivery, read_resource)
    result = dict(type="computer_call_output", call_id=call_id,
                  output=dict(type="computer_screenshot", image_url="data:image/png;base64," + data))
    if checks:
        result["acknowledged_safety_checks"] = deepcopy(checks)
    return result, observation


def gemini(call, function_call, observation, *, current_url, approve=None,
           max_long_edge=1280, pixels_per_detent=100, image_delivery="inline", read_resource=None,
           host_platform=None, verify_field_focus=None):
    """Return (GenerateContent functionResponse part, observation); stop on error."""
    edge = _int(max_long_edge, 320, 1568)
    _delivery(image_delivery, read_resource)
    name = _string(_object(function_call).get("name"))
    if not callable(current_url):
        raise AdapterError("Gemini requires a current URL provider")
    func_id = _string(function_call["id"]) if "id" in function_call else None
    args = _object(function_call.get("args", {})).copy()
    safety = args.pop("safety_decision", {})
    decision = _object(safety).get("decision")
    if "safety_decision" in function_call.get("args", {}) and decision not in ("allow", "require_confirmation"):
        raise AdapterError("Gemini blocked this action or returned an unknown safety decision")
    commands = _gemini(name, args, observation, pixels_per_detent, host_platform)
    if decision == "require_confirmation":
        _approve(approve, function_call)
    if name == "type_text_at" and args.get("clear_before_typing", True) and verify_field_focus is not None:
        _, observation, _ = _capture(call, commands[:1], observation, False, edge, image_delivery, read_resource)
        if verify_field_focus(deepcopy(function_call)) is not True:
            raise AdapterError("Gemini clear refused: intended editable field did not gain focus")
        commands = commands[1:]
    _, observation, data = _capture(call, commands, observation, True, edge, image_delivery, read_resource)
    response = dict(url=_string(current_url(), 8192))
    if decision == "require_confirmation":
        response["safety_acknowledgement"] = "true"
    result = dict(name=name, response=response, parts=[dict(inlineData=dict(mimeType="image/png", data=data))])
    if func_id:
        result["id"] = func_id
    return dict(functionResponse=result), observation


def observe(call, *, max_long_edge=1280, image_delivery="inline", read_resource=None) -> HybridObservation:
    """Optional MCP observation; vendor-native input remains pixel-based.

    Marks and pixels share this result's reference. Another full observation
    replaces it. Labels are untrusted desktop content, not instructions.
    """
    return parse_observe_result(call("metadesk_computer", {
        "action": "observe", "max_long_edge": _int(max_long_edge, 320, 1568),
        "image_delivery": _delivery(image_delivery, read_resource),
    }), read_resource=read_resource)

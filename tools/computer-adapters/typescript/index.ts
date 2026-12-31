/** Translate completed vendor calls on a single authenticated MCP session. */
import {AdapterError, object, observeResult, parseObserveResult, parseResult, resolveResult} from "./result.ts";
import type {HybridObservation, JsonObject, Observation, ReadResource} from "./result.ts";
export {AdapterError, parseObserveResult, parseResult};
export type {HybridObservation, Observation};

type Command = JsonObject & {action: string};
type Call = (name: "metadesk_computer", args: Command) => unknown | Promise<unknown>;
type Settings = {
    approve?: (request: JsonObject) => boolean | Promise<boolean>;
    maxLongEdge?: number;
    pixelsPerDetent?: number;
    transport?: "stdio" | "http";
    imageDelivery?: "inline" | "resource_link";
    readResource?: ReadResource;
    pointer?: AnthropicPointer;
    hostPlatform?: string;
};
type Shot = Observation | undefined;

const directions = ["up", "down", "left", "right"];
const clicks = ["left_click", "right_click", "middle_click", "double_click", "triple_click"];
const aliases = new Map(Object.entries({
    return: "enter", escape: "esc", control: "ctrl", option: "alt", cmd: "super", command: "super",
    meta: "super", arrowup: "up", arrowdown: "down", arrowleft: "left", arrowright: "right",
    page_up: "pageup", page_down: "pagedown",
}));

function fields(value: JsonObject, allowed = "") {
    if (Object.keys(value).some(k => !allowed.split(" ").filter(Boolean).includes(k)))
        throw new AdapterError("Unsupported action fields");
}
function integer(value: unknown, min: number, max: number): number {
    if (typeof value !== "number" || !Number.isInteger(value) || value < min || value > max)
        throw new AdapterError("Integer outside supported range");
    return value;
}
function string(value: unknown, limit = 1023): string {
    if (typeof value !== "string" || !value || value.includes("\0") ||
        new TextEncoder().encode(value).length > limit)
        throw new AdapterError("Invalid string");
    return value;
}
function typeCommands(text: unknown): Command[] {
    if (typeof text !== "string" || !text || text.includes("\0") || /[\uD800-\uDFFF]/u.test(text))
        throw new AdapterError("Invalid string");
    const result: Command[] = [];
    const bytes = new TextEncoder().encode(text);
    const decoder = new TextDecoder("utf-8", {ignoreBOM: true, fatal: true});
    for (let start = 0; start < bytes.length;) {
        let end = Math.min(start + 1023, bytes.length);
        while (end < bytes.length && (bytes[end] & 0xc0) === 0x80) --end;
        result.push({action: "type", text: decoder.decode(bytes.subarray(start, end))});
        start = end;
    }
    return result;
}

/** Optional fallback state owned by one serial MCP session, never shared. */
export class AnthropicPointer {
    observation?: Observation;
    coordinate?: readonly [number, number];

    clear() {
        this.observation = this.coordinate = undefined;
    }
}
const noPointer = "Host does not support coordinate-free left_mouse_down; move the pointer first";

function keys(values: unknown, limit = 8): string[] {
    if (!Array.isArray(values) || values.length < 1 || values.length > limit)
        throw new AdapterError("Unsupported key count");
    return values.map(v => {
        const name = string(v, 64).toLowerCase();
        return aliases.get(name) ?? name;
    });
}
function modifiers(values: unknown) {
    const names = keys(values, 4).map(v => ["ctrl", "shift", "alt", "super"].includes(v) ? "l" + v : v);
    if (new Set(names).size !== names.length ||
        names.some(v => !/^[lr](ctrl|shift|alt|super)$/.test(v)))
        throw new AdapterError("Unsupported held modifier");
    return names;
}
function wait(ms: unknown): Command[] {
    const total = integer(ms, 1, 300_000);
    return Array.from({length: Math.ceil(total / 10_000)},
        (_, i) => ({action: "wait", duration_ms: Math.min(10_000, total - i * 10_000)}));
}
function milliseconds(seconds: unknown) {
    if (typeof seconds !== "number" || !(seconds > 0 && seconds <= 300))
        throw new AdapterError("Duration must be in (0, 300] seconds");
    return Math.round(seconds * 1000);
}
function point(value: unknown, shot: Shot, normalized = false, edge = false) {
    if (!shot) throw new AdapterError("Coordinate requires the screenshot seen by the model");
    if (!Array.isArray(value) || value.length !== 2) throw new AdapterError("Expected a pair of coordinates");
    return [
        integer(value[0], 0, normalized ? 999 : shot.width - 1 + Number(edge)),
        integer(value[1], 0, normalized ? 999 : shot.height - 1 + Number(edge)),
    ];
}
function ground(action: string, shot: Shot, value: unknown, normalized = false): Command {
    return {action, coordinate: point(value, shot, normalized), screenshot_id: shot!.screenshot_id,
        ...(normalized ? {coordinate_space: "normalized_1000"} : {})};
}
function xy(value: JsonObject) { return [value.x, value.y]; }
function detents(value: unknown, ratio: number) {
    const px = integer(value, -2147483647, 2147483647);
    ratio = integer(ratio, 1, 1000);
    return integer(px ? Math.sign(px) * Math.max(1, Math.round(Math.abs(px) / ratio)) : 0, -120, 120);
}
function direction(value: unknown) {
    if (typeof value !== "string" || !directions.includes(value)) throw new AdapterError("Invalid scroll direction");
    return value;
}
function emptyKeys(value: unknown) { return value == null || (Array.isArray(value) && value.length === 0); }

function anthropicCommands(action: string, a: JsonObject, shot: Shot, ga: boolean): Command[] {
    if (action === "left_mouse_down" && !("coordinate" in a)) {
        fields(a);
        return [{action}];
    }
    if (clicks.includes(action) || action === "mouse_move" || action === "left_mouse_down") {
        fields(a, clicks.includes(action) ? "coordinate text" : "coordinate");
        const cmd = ground(action, shot, a.coordinate);
        if ("text" in a) cmd.key_modifiers = modifiers(string(a.text).split("+"));
        return [cmd];
    }
    switch (action) {
        case "left_click_drag":
            fields(a, "coordinate start_coordinate");
            return [{...ground(action, shot, a.coordinate), start_coordinate: point(a.start_coordinate, shot)}];
        case "scroll":
            fields(a, "coordinate scroll_direction scroll_amount text");
            if (a.text != null && a.text !== "")
                throw new AdapterError("Modified Anthropic scroll is unsupported by Metadesk");
            return [{...ground(action, shot, a.coordinate), scroll_direction: direction(a.scroll_direction),
                scroll_amount: integer(a.scroll_amount, 1, 120)}];
        case "zoom": {
            fields(a, "region");
            if (!Array.isArray(a.region) || a.region.length !== 4) throw new AdapterError("Expected a zoom region");
            const start = point(a.region.slice(0, 2), shot);
            const end = point(a.region.slice(2), shot, false, true);
            if (end[0] <= start[0] || end[1] <= start[1]) throw new AdapterError("Empty zoom region");
            return [{action, screenshot_id: shot!.screenshot_id, region: [...start, ...end]}];
        }
        case "type":
            fields(a, "text");
            return typeCommands(a.text);
        case "key":
            fields(a, ga ? "text repeat" : "text");
            return [{action, keys: keys(string(a.text).split("+")),
                repeat: integer("repeat" in a ? a.repeat : 1, 1, 10)}];
        case "hold_key":
            fields(a, "text duration");
            return [{action, key: keys(string(a.text).split("+"), 1)[0],
                duration_ms: integer(milliseconds(a.duration), 1, 5000)}];
        case "wait":
            fields(a, "duration");
            return wait(milliseconds(a.duration));
        case "screenshot":
        case "cursor_position":
        case "left_mouse_up":
            fields(a);
            return [{action}];
        default: throw new AdapterError("Unsupported Anthropic action");
    }
}

function openaiCommands(value: unknown, shot: Shot, ratio: number): Command[] {
    const {type, ...a} = object(value);
    switch (type) {
        case "click":
        case "double_click":
        case "move": {
            fields(a, {click: "x y button keys", double_click: "x y keys", move: "x y keys"}[type]);
            let action: string = type === "move" ? "mouse_move" : type;
            if (type === "click") {
                const button = "button" in a ? a.button : "left";
                if (button !== "left" && button !== "right" && button !== "wheel")
                    throw new AdapterError("Unsupported mouse button");
                action = button === "wheel" ? "middle_click" : button + "_click";
            }
            const cmd = ground(action, shot, xy(a));
            if (!emptyKeys(a.keys)) {
                if (type === "move") throw new AdapterError("Modified mouse move is unsupported");
                cmd.key_modifiers = modifiers(a.keys);
            }
            return [cmd];
        }
        case "drag": {
            fields(a, "path keys");
            if (!Array.isArray(a.path) || a.path.length < 2 || a.path.length > 64 ||
                ("keys" in a && !emptyKeys(a.keys)))
                throw new AdapterError("Unsupported drag path or modifiers");
            const path = a.path.map(p => point(xy(object(p)), shot));
            return [{action: "left_click_drag", path, screenshot_id: shot!.screenshot_id}];
        }
        case "scroll": {
            fields(a, "x y scroll_x scroll_y keys");
            if ("keys" in a && !emptyKeys(a.keys)) throw new AdapterError("Modified scroll is unsupported");
            const dx = detents(a.scroll_x, ratio), dy = -detents(a.scroll_y, ratio) || 0;
            if (!(dx || dy)) throw new AdapterError("Empty scroll");
            return [{...ground(type, shot, xy(a)), dx, dy}];
        }
        case "keypress":
            fields(a, "keys");
            return [{action: "key", keys: keys(a.keys)}];
        case "type":
            fields(a, "text");
            return typeCommands(a.text);
        case "wait":
            fields(a, "duration_ms");
            return wait("duration_ms" in a ? a.duration_ms : 1000);
        case "screenshot":
            fields(a);
            return [{action: type}];
        default: throw new AdapterError("Unsupported OpenAI action");
    }
}

function geminiCommands(name: string, a: JsonObject, shot: Shot, ratio: number, hostPlatform?: string): Command[] {
    switch (name) {
        case "click_at":
        case "hover_at":
            fields(a, "x y");
            return [ground(name === "click_at" ? "left_click" : "mouse_move", shot, xy(a), true)];
        case "type_text_at": {
            fields(a, "x y text press_enter clear_before_typing");
            const clear = "clear_before_typing" in a ? a.clear_before_typing : true;
            const enter = "press_enter" in a ? a.press_enter : true;
            if (typeof clear !== "boolean") throw new AdapterError("Invalid clear_before_typing");
            if (typeof enter !== "boolean") throw new AdapterError("Invalid press_enter");
            const typing = typeCommands(a.text);
            const commands: Command[] = [ground("left_click", shot, xy(a), true)];
            if (clear) {
                const platform = hostPlatform ?? (globalThis as {process?: {platform: string}}).process?.platform;
                let modifier: string;
                if (platform === "darwin" || platform === "macos") modifier = "super";
                else if (platform === "win32" || platform === "windows" || platform === "linux") modifier = "ctrl";
                else throw new AdapterError("Specify the host platform for Gemini field clearing");
                commands.push({action: "key", keys: [modifier, "a"]}, {action: "key", keys: ["backspace"]});
            }
            commands.push(...typing);
            if (enter) commands.push({action: "key", keys: ["enter"]});
            return commands;
        }
        case "scroll_at": {
            fields(a, "x y direction magnitude");
            const cmd = ground("scroll", shot, xy(a), true);
            const d = direction(a.direction);
            const extent = d === "up" || d === "down" ? shot!.height : shot!.width;
            const magnitude = integer("magnitude" in a ? a.magnitude : 800, 1, 999);
            const px = Math.max(1, Math.round(magnitude * extent / 1000));
            return [{...cmd, scroll_direction: d, scroll_amount: detents(px, ratio)}];
        }
        case "drag_and_drop":
            fields(a, "x y destination_x destination_y");
            return [{...ground("left_click_drag", shot, [a.destination_x, a.destination_y], true),
                start_coordinate: point(xy(a), shot, true)}];
        case "key_combination":
            fields(a, "keys");
            return [{action: "key", keys: keys(string(a.keys).split("+"))}];
        case "wait_5_seconds":
            fields(a);
            return wait(5000);
        default: throw new AdapterError("Unsupported Gemini action");
    }
}

function delivery({imageDelivery = "inline", readResource}: Settings) {
    if (imageDelivery !== "inline" && imageDelivery !== "resource_link")
        throw new AdapterError("Unsupported image delivery");
    if (imageDelivery === "resource_link" && typeof readResource !== "function")
        throw new AdapterError("Image resource link requires MCP resources/read");
    return imageDelivery;
}

async function capture(call: Call, commands: Command[], shot: Shot, finalImage: boolean, maxLongEdge: number, settings: Settings) {
    let result: ReturnType<typeof parseResult> = {metadata: {}};
    for (const [i, cmd] of commands.entries()) {
        const image = ["screenshot", "zoom"].includes(cmd.action) || (finalImage && i === commands.length - 1);
        if (!["screenshot", "zoom", "cursor_position"].includes(cmd.action)) cmd.screenshot_after = image;
        if (image) Object.assign(cmd, {max_long_edge: maxLongEdge, image_delivery: delivery(settings)});
        result = await resolveResult(await call("metadesk_computer", cmd), image, cmd.action !== "zoom", settings.readResource);
        if (result.observation && cmd.action !== "zoom") shot = result.observation;
    }
    return {...result, observation: shot};
}

async function approve(callback: Settings["approve"], request: JsonObject) {
    if (!callback || await callback(structuredClone(request)) !== true)
        throw new AdapterError("Human confirmation is required");
}

export async function anthropic(call: Call, blocks: unknown[], observation?: Observation, settings: Settings = {}) {
    const edge = integer(settings.maxLongEdge ?? 1280, 320, 1568);
    delivery(settings);
    if (settings.transport !== undefined && settings.transport !== "stdio" && settings.transport !== "http")
        throw new AdapterError("Unknown MCP transport");
    const grounded = observation;
    const pointer = settings.pointer ?? new AnthropicPointer();
    const results: JsonObject[] = [];
    let failed = false;
    for (const [i, value] of blocks.entries()) {
        const block = object(value);
        const result: JsonObject = {type: "tool_result", tool_use_id: string(block.id)};
        try {
            if (failed) throw new AdapterError("Not executed: an earlier computer action in this turn failed.");
            const {action: legacyAction, ...args} = object(block.input);
            if (block.type !== "tool_use") throw new AdapterError("Expected an Anthropic tool_use block");
            const ga = block.toolset_name === "computer";
            if (!ga && ("toolset_name" in block || block.name !== "computer"))
                throw new AdapterError("Not an Anthropic computer tool");
            if (ga && "action" in object(block.input)) throw new AdapterError("Unsupported action fields");
            const action = string(ga ? block.name : legacyAction);
            if (settings.transport === "http" && ["hold_key", "left_mouse_down"].includes(action))
                throw new AdapterError("Action requires host stdio");
            const commands = anthropicCommands(action, args, grounded, ga);
            if (commands.some(cmd => "screenshot_id" in cmd) && observation !== grounded)
                throw new AdapterError("Screenshot precedes a grounded action in the same batch");
            if (settings.approve) await approve(settings.approve, block);
            const old = observation;
            const finalImage = !ga && action !== "cursor_position" && i === blocks.length - 1;
            const execute = (steps: Command[]) => capture(call, steps, old, finalImage, edge, settings);
            let r;
            try {
                r = await execute(commands);
            } catch (e) {
                if (!(action === "left_mouse_down" && !("coordinate" in args) &&
                    e instanceof AdapterError && e.admissionInvalidArgs))
                    throw e;
                // An older host rejects this shape before submitting input.
                if (!grounded || old !== grounded || pointer.observation?.screenshot_id !== grounded.screenshot_id ||
                    pointer.observation.width !== grounded.width || pointer.observation.height !== grounded.height ||
                    !pointer.coordinate)
                    throw new AdapterError(noPointer, {cause: e});
                r = await execute([ground(action, grounded, pointer.coordinate)]);
            }
            observation = r.observation;
            // The move and its own post-action image share one host-fenced
            // capture generation. Matching full-frame dimensions preserve the
            // mapping. Do not carry the state across other captures.
            if (action === "mouse_move" && r.metadata.injection === "submitted" && observation &&
                grounded?.width === observation.width && grounded.height === observation.height) {
                pointer.observation = observation;
                pointer.coordinate = commands[0].coordinate as [number, number];
            } else if (!["wait", "key", "type", "hold_key", "zoom", "cursor_position", "left_mouse_up"].includes(action) ||
                old !== observation) pointer.clear();
            result.content = r.data ? [{type: "image", source: {type: "base64", media_type: "image/png", data: r.data}}] :
                action === "cursor_position" ? JSON.stringify(point(r.metadata.coordinate, observation)) : "OK";
        } catch (e) {
            pointer.clear();
            if (!(e instanceof AdapterError)) throw e;
            failed = true;
            observation = undefined;
            Object.assign(result, {content: e.message, is_error: true});
        }
        results.push(result);
    }
    return [results, observation] as const;
}

export async function openai(call: Call, value: unknown, observation?: Observation, settings: Settings = {}) {
    const edge = integer(settings.maxLongEdge ?? 1280, 320, 1568);
    delivery(settings);
    const item = object(structuredClone(value));
    if (item.type !== "computer_call" || ("status" in item && item.status !== "completed"))
        throw new AdapterError("Expected a completed OpenAI computer_call");
    const call_id = string(item.call_id, 64);
    if (!Array.isArray(item.actions) || !item.actions.length) throw new AdapterError("Expected OpenAI GA actions[]");
    const commands = item.actions.flatMap(a => openaiCommands(a, observation, settings.pixelsPerDetent ?? 100));
    let captured = false;
    for (const cmd of commands) {
        if (captured && "screenshot_id" in cmd)
            throw new AdapterError("Screenshot precedes a grounded action in the same batch");
        captured ||= cmd.action === "screenshot";
    }
    const checks = "pending_safety_checks" in item ? item.pending_safety_checks : [];
    if (!Array.isArray(checks)) throw new AdapterError("Invalid OpenAI safety checks");
    const ids = new Set<string>();
    for (const check of checks.map(object)) {
        const id = string(check.id);
        if (ids.has(id) || [check.code, check.message].some(v => v != null && typeof v !== "string"))
            throw new AdapterError("Invalid OpenAI safety checks");
        ids.add(id);
    }
    if (checks.length) await approve(settings.approve, item);
    const r = await capture(call, commands, observation, true, edge, settings);
    return [{type: "computer_call_output", call_id,
        output: {type: "computer_screenshot", image_url: "data:image/png;base64," + r.data},
        ...(checks.length ? {acknowledged_safety_checks: structuredClone(checks)} : {})}, r.observation] as const;
}

export async function gemini(call: Call, value: unknown, observation: Shot,
    settings: Settings & {currentUrl: () => string | Promise<string>;
        verifyFieldFocus?: (request: JsonObject) => boolean | Promise<boolean>}) {
    const edge = integer(settings.maxLongEdge ?? 1280, 320, 1568);
    delivery(settings);
    if (typeof settings.currentUrl !== "function") throw new AdapterError("Gemini requires a current URL provider");
    const item = object(value);
    const name = string(item.name);
    const id = "id" in item ? string(item.id) : undefined;
    const input = object("args" in item ? item.args : {});
    const {safety_decision, ...args} = input;
    const decision = "safety_decision" in input ? object(safety_decision).decision : undefined;
    if ("safety_decision" in input && decision !== "allow" && decision !== "require_confirmation")
        throw new AdapterError("Gemini blocked this action or returned an unknown safety decision");
    let commands = geminiCommands(name, args, observation, settings.pixelsPerDetent ?? 100, settings.hostPlatform);
    if (decision === "require_confirmation") await approve(settings.approve, item);
    if (name === "type_text_at" && args.clear_before_typing !== false && settings.verifyFieldFocus) {
        const focused = await capture(call, commands.slice(0, 1), observation, false, edge, settings);
        observation = focused.observation;
        if (await settings.verifyFieldFocus(structuredClone(item)) !== true)
            throw new AdapterError("Gemini clear refused: intended editable field did not gain focus");
        commands = commands.slice(1);
    }
    const r = await capture(call, commands, observation, true, edge, settings);
    return [{functionResponse: {
        name, ...(id ? {id} : {}),
        response: {url: string(await settings.currentUrl(), 8192),
            ...(decision === "require_confirmation" ? {safety_acknowledgement: "true"} : {})},
        parts: [{inlineData: {mimeType: "image/png", data: r.data}}],
    }}, r.observation] as const;
}


/** Optional MCP observation. Labels are untrusted; vendor input stays pixel-based. */
export async function observe(call: Call, settings: Settings = {}): Promise<HybridObservation> {
    const args = {action: "observe", max_long_edge: integer(settings.maxLongEdge ?? 1280, 320, 1568),
        image_delivery: delivery(settings)};
    return observeResult(await resolveResult(await call("metadesk_computer", args), true, true, settings.readResource));
}

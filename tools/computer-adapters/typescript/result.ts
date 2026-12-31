// Decode the Metadesk computer CallToolResult, independent of vendor wire shapes.
export class AdapterError extends Error {
    readonly code: unknown;
    readonly injection: unknown;

    constructor(message: string, details: {code?: unknown; injection?: unknown} = {}) {
        super(message);
        this.code = details.code;
        this.injection = details.injection;
    }
}
export interface Observation { screenshot_id: string; width: number; height: number; }
export type JsonObject = Record<string, unknown>;

export function object(value: unknown): JsonObject {
    if (!value || typeof value !== "object" || Array.isArray(value))
        throw new AdapterError("Expected an object");
    return value as JsonObject;
}

export function parseResult(value: unknown, expectImage: boolean, coordinateReference = true) {
    const result = object(value);
    if ("error" in result) throw new AdapterError("Invalid MCP tool result");
    const blocks = result.content;
    if (!Array.isArray(blocks) || !blocks.length) throw new AdapterError("Missing Metadesk metadata");
    let metadata: JsonObject;
    try {
        const head = object(blocks[0]);
        if (head.type !== "text" || typeof head.text !== "string") throw new Error();
        metadata = object(JSON.parse(head.text));
    } catch {
        throw new AdapterError("Invalid Metadesk metadata");
    }
    const {injection, effect} = metadata;
    if (result.isError === true)
        throw new AdapterError("Metadesk refused or failed the call", {code: metadata.code, injection});
    if (("isError" in result && result.isError !== false) || metadata.state !== "ready" ||
        "code" in metadata || "observation_code" in metadata ||
        !((injection === "none" && effect === "none") || (injection === "submitted" && effect === "unverified")))
        throw new AdapterError("Metadesk did not confirm completion", {injection});
    if (!expectImage) {
        if (blocks.length !== 1) throw new AdapterError("Unexpected MCP content without a screenshot");
        return {metadata};
    }
    const image = blocks.length === 2 ? blocks[1] : undefined;
    const {screenshot_id, width, height, scale, fresh, coordinate_reference} = metadata;
    const extent = (n: unknown): n is number =>
        typeof n === "number" && Number.isInteger(n) && n >= 1 && n <= 1568;
    const ratio = (n: unknown) => typeof n === "number" && n > 0 && n <= 1;
    if (image?.type !== "image" || image.mimeType !== "image/png" ||
        typeof image.data !== "string" || image.data.length % 4 !== 0 ||
        !/^[A-Za-z0-9+/]+={0,2}$/.test(image.data) ||
        typeof screenshot_id !== "string" || !screenshot_id || screenshot_id.includes("\0") ||
        new TextEncoder().encode(screenshot_id).length > 128 || !extent(width) || !extent(height) ||
        !scale || typeof scale !== "object" || !ratio((scale as JsonObject).x) || !ratio((scale as JsonObject).y) ||
        typeof fresh !== "boolean" || coordinate_reference !== coordinateReference)
        throw new AdapterError("Expected an inline PNG and its screenshot metadata", {injection});
    return {metadata, observation: coordinateReference ? {screenshot_id, width, height} : undefined, data: image.data};
}

export interface Mark {
    id: string;
    role: string;
    name: string;
    bbox: readonly [number, number, number, number];
}

export interface HybridObservation {
    observation: Observation;
    a11y_status: "ok" | "unavailable";
    marks_truncated: boolean;
    marks: readonly Mark[];
    image_data: string;
}

export function parseObserveResult(value: unknown): HybridObservation {
    const result = parseResult(value, true);
    const {a11y_status, marks_truncated, marks} = result.metadata;
    const invalid = "Invalid Metadesk observation marks";
    if (!result.observation || !result.data || (a11y_status !== "ok" && a11y_status !== "unavailable") ||
        typeof marks_truncated !== "boolean" || !Array.isArray(marks) || marks.length > 50 ||
        (a11y_status === "unavailable" && (marks.length || marks_truncated)))
        throw new AdapterError(invalid);
    const {width, height} = result.observation;
    const header = atob(result.data.slice(0, 32));
    const bytes = Uint8Array.from(header, c => c.charCodeAt(0));
    const png = new DataView(bytes.buffer);
    if (bytes.length !== 24 || header.slice(0, 16) !== "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR" ||
        png.getUint32(16) !== width || png.getUint32(20) !== height)
        throw new AdapterError("Observation PNG dimensions do not match Metadesk metadata");
    const seen = new Set<string>();
    const parsed = marks.map((value): Mark => {
        if (!value || typeof value !== "object" || Array.isArray(value)) throw new AdapterError(invalid);
        const {id, role, name, bbox} = object(value);
        if (typeof id !== "string" || !id || id.includes("\0") || seen.has(id) ||
            typeof role !== "string" || !role || typeof name !== "string" ||
            !Array.isArray(bbox) || bbox.length !== 4 || !bbox.every(Number.isInteger) ||
            !(0 <= bbox[0] && bbox[0] < bbox[2] && bbox[2] <= width &&
              0 <= bbox[1] && bbox[1] < bbox[3] && bbox[3] <= height))
            throw new AdapterError(invalid);
        seen.add(id);
        return {id, role, name, bbox: [bbox[0], bbox[1], bbox[2], bbox[3]]};
    });
    return {observation: result.observation, image_data: result.data,
        a11y_status, marks_truncated, marks: parsed};
}

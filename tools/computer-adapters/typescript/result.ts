// Decode the Metadesk computer CallToolResult, independent of vendor wire shapes.
export class AdapterError extends Error {
    readonly code: unknown;
    readonly injection: unknown;
    readonly admissionInvalidArgs: boolean;

    constructor(message: string, details: {code?: unknown; injection?: unknown; cause?: unknown; admissionInvalidArgs?: boolean} = {}) {
        super(message, {cause: details.cause});
        this.code = details.code;
        this.injection = details.injection;
        this.admissionInvalidArgs = details.admissionInvalidArgs ?? false;
    }
}
export interface Observation { screenshot_id: string; width: number; height: number; }
export type JsonObject = Record<string, unknown>;

export function object(value: unknown): JsonObject {
    if (!value || typeof value !== "object" || Array.isArray(value))
        throw new AdapterError("Expected an object");
    return value as JsonObject;
}

function inspectResult(value: unknown, expectImage: boolean, coordinateReference: boolean) {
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
        throw new AdapterError("Metadesk refused or failed the call", {code: metadata.code, injection,
            admissionInvalidArgs: metadata.state === "failed" && metadata.code === "invalid_args" && !("injection" in metadata)});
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
    if ((image?.type !== "image" && image?.type !== "resource_link") || image.mimeType !== "image/png" ||
        typeof screenshot_id !== "string" || !screenshot_id || screenshot_id.includes("\0") ||
        new TextEncoder().encode(screenshot_id).length > 128 || !extent(width) || !extent(height) ||
        !scale || typeof scale !== "object" || !ratio((scale as JsonObject).x) || !ratio((scale as JsonObject).y) ||
        typeof fresh !== "boolean" || coordinate_reference !== coordinateReference)
        throw new AdapterError("Expected an inline PNG and its screenshot metadata", {injection});
    return {metadata, image: object(image), frame: {screenshot_id, width, height}, coordinateReference};
}

const PNG_BASE64_MAX = 4 * Math.ceil(5 * 1024 * 1024 / 3);
const RESOURCE_URI = /^metadesk:\/\/computer-image\/[0-9a-f]{32}$/;
export type ReadResource = (uri: string) => unknown | Promise<unknown>;

function pngDimensions(data: string, frame: Observation, injection?: unknown) {
    const header = atob(data.slice(0, 32));
    const bytes = Uint8Array.from(header, c => c.charCodeAt(0));
    const png = new DataView(bytes.buffer);
    if (bytes.length !== 24 || header.slice(0, 16) !== "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR" ||
        png.getUint32(16) !== frame.width || png.getUint32(20) !== frame.height)
        throw new AdapterError("Observation PNG dimensions do not match Metadesk metadata", {injection});
}

const PNG_CRC = Uint32Array.from({length: 256}, (_, byte) => {
    let crc = byte;
    for (let i = 0; i < 8; ++i) crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
    return crc;
});

function validateLinkedPng(data: string, frame: Observation, injection: unknown) {
    pngDimensions(data, frame, injection);
    const bytes = Uint8Array.from(atob(data), c => c.charCodeAt(0));
    const png = new DataView(bytes.buffer);
    let hasData = false;
    for (let offset = 8; offset + 12 <= bytes.length;) {
        const length = png.getUint32(offset);
        const kind = png.getUint32(offset + 4);
        const end = offset + 8 + length;
        if (end + 4 > bytes.length) break;
        let crc = 0xffffffff;
        for (let i = offset + 4; i < end; ++i) crc = PNG_CRC[(crc ^ bytes[i]) & 255] ^ (crc >>> 8);
        if (((~crc) >>> 0) !== png.getUint32(end)) break;
        if (kind === 0x49444154 && length) hasData = true; // IDAT
        if (kind === 0x49454e44) { // IEND
            if (!length && hasData && end + 4 === bytes.length) return;
            break;
        }
        offset = end + 4;
    }
    throw new AdapterError("Invalid or incomplete Metadesk PNG resource", {injection});
}

function finishImage(result: ReturnType<typeof inspectResult>, data: unknown) {
    const {metadata, image, frame, coordinateReference} = result;
    if (!image || !frame) return {metadata};
    const {injection} = metadata;
    if (typeof data !== "string" || data.length > PNG_BASE64_MAX || data.length % 4 !== 0 ||
        !/^[A-Za-z0-9+/]+={0,2}$/.test(data))
        throw new AdapterError("Expected an inline PNG and its screenshot metadata", {injection});
    if (image.type === "resource_link") validateLinkedPng(data, frame, injection);
    return {metadata, observation: coordinateReference ? frame : undefined, data};
}

export function parseResult(value: unknown, expectImage: boolean, coordinateReference = true) {
    const result = inspectResult(value, expectImage, coordinateReference);
    if (result.image?.type === "resource_link")
        throw new AdapterError("Image resource link requires MCP resources/read", {injection: result.metadata.injection});
    return finishImage(result, result.image?.data);
}

export async function resolveResult(value: unknown, expectImage: boolean, coordinateReference: boolean,
    readResource?: ReadResource) {
    const result = inspectResult(value, expectImage, coordinateReference);
    const {image, metadata: {injection}} = result;
    if (image?.type !== "resource_link") return finishImage(result, image?.data);
    const uri = image.uri;
    if (typeof uri !== "string" || !RESOURCE_URI.test(uri))
        throw new AdapterError("Invalid Metadesk image resource link", {injection});
    if (typeof readResource !== "function")
        throw new AdapterError("Image resource link requires MCP resources/read", {injection});
    let reply: unknown;
    try { reply = await readResource(uri); }
    catch (cause) { throw new AdapterError("Metadesk image resource read failed", {injection, cause}); }
    const contents = reply && typeof reply === "object" && !("error" in reply)
        ? (reply as JsonObject).contents : undefined;
    if (!Array.isArray(contents) || contents.length !== 1 ||
        contents[0]?.uri !== uri || contents[0]?.mimeType !== "image/png")
        throw new AdapterError("Invalid Metadesk image resource result", {injection});
    return finishImage(result, contents[0].blob);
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
    return observeResult(parseResult(value, true));
}

export function observeResult(result: ReturnType<typeof parseResult>): HybridObservation {
    const {a11y_status, marks_truncated, marks} = result.metadata;
    const invalid = "Invalid Metadesk observation marks";
    if (!result.observation || !result.data || (a11y_status !== "ok" && a11y_status !== "unavailable") ||
        typeof marks_truncated !== "boolean" || !Array.isArray(marks) || marks.length > 50 ||
        (a11y_status === "unavailable" && (marks.length || marks_truncated)))
        throw new AdapterError(invalid);
    const {width, height} = result.observation;
    pngDimensions(result.data, result.observation);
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

// Provisional Item 2 result decoder. No vendor-specific fields here.
export class AdapterError extends Error {}
export interface Observation { screenshot_id: string; width: number; height: number; }
export type JsonObject = Record<string, unknown>;

export function object(value: unknown): JsonObject {
    if (!value || typeof value !== "object" || Array.isArray(value))
        throw new AdapterError("Expected an object");
    return value as JsonObject;
}

export function parseResult(value: unknown, expectImage: boolean) {
    const result = object(value);
    if (("isError" in result && result.isError !== false) || "error" in result)
        throw new AdapterError("Metadesk refused or failed the call");
    if (!Array.isArray(result.content)) throw new AdapterError("Invalid MCP content");
    const blocks = result.content.map(object);
    const text = blocks.find(b => b.type === "text");
    if (!text && !("structuredContent" in result)) throw new AdapterError("Missing Metadesk metadata");
    let metadata: JsonObject;
    try {
        metadata = object("structuredContent" in result ? result.structuredContent :
            text ? JSON.parse(String(text.text)) : {});
    } catch {
        throw new AdapterError("Invalid Metadesk metadata");
    }
    if ("error" in metadata || ("ok" in metadata && metadata.ok !== true) ||
        ![undefined, null, "unverified", "verified"].includes(metadata.effect as string) ||
        ![undefined, null, "ready", "ok"].includes(metadata.state as string) ||
        ![undefined, null, "ready", "ok", "completed"].includes(metadata.status as string))
        throw new AdapterError("Metadesk did not confirm completion");
    if (!expectImage) return {metadata};
    const images = blocks.filter(b => b.type === "image");
    const {screenshot_id, width, height} = metadata;
    const validExtent = (n: unknown): n is number =>
        typeof n === "number" && Number.isInteger(n) && n >= 1 && n <= 1568;
    if (images.length !== 1 || images[0].mimeType !== "image/png" ||
        typeof images[0].data !== "string" || images[0].data.length % 4 !== 0 ||
        !/^[A-Za-z0-9+/]+={0,2}$/.test(images[0].data) ||
        typeof screenshot_id !== "string" || !screenshot_id || screenshot_id.includes("\0") ||
        new TextEncoder().encode(screenshot_id).length > 128 ||
        !validExtent(width) || !validExtent(height))
        throw new AdapterError("Expected an inline PNG and its screenshot metadata");
    return {metadata, observation: {screenshot_id, width, height}, data: images[0].data};
}

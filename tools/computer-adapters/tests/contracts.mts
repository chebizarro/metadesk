import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {AdapterError, AnthropicPointer, anthropic, gemini, observe, openai, parseObserveResult} from "../typescript/index.ts";

const {cases, replies} = JSON.parse(readFileSync(new URL("./contracts.json", import.meta.url), "utf8"));
for (const c of cases) {
    const requests: unknown[] = [];
    const advice: unknown[] = [];
    const reads: string[] = [];
    const focusChecks: unknown[] = [];
    const call = (name: string, args: unknown) => {
        assert.equal(name, "metadesk_computer", c.name);
        const index = requests.push(structuredClone(args)) - 1;
        assert.ok(index < c.replies.length, c.name);
        return replies[c.replies[index]];
    };
    const settings = {...("transport" in c ? {transport: c.transport} : {}),
        ...("image_delivery" in c ? {imageDelivery: c.image_delivery} : {}),
        ...("resource_reply" in c ? {readResource: async (uri: string) => {
            reads.push(uri);
            if (c.resource_reply === "throw") throw new Error("MCP read failed");
            return replies[c.resource_reply];
        }} : {}), ...("approve" in c ? {approve: (request: unknown) => {
        advice.push(request);
        return c.approve;
    }} : {})};
    const shot = c.observed_reply ? parseObserveResult(replies[c.observed_reply]).observation :
        {screenshot_id: "seen", width: 800, height: 600};
    const run = async () => {
        switch (c.vendor) {
            case "observe": {
                const view = await observe(call, settings);
                return [view, view.observation] as const;
            }
            case "anthropic": {
                if (!c.turns) return anthropic(call, c.input, shot, settings);
                const pointer = new AnthropicPointer();
                const results = [];
                let current = shot;
                for (const blocks of c.turns) {
                    const [output, observation] = await anthropic(call, blocks, current, {...settings, pointer});
                    results.push(...output);
                    current = observation;
                }
                return [results, current] as const;
            }
            case "openai": return openai(call, c.input, shot, settings);
            case "gemini": return gemini(call, c.input, shot, {
                ...settings, hostPlatform: c.host_platform, currentUrl: () => "https://example.org/form",
                ...("verify_field_focus" in c ? {verifyFieldFocus: async (request: unknown) => {
                    focusChecks.push(request);
                    return c.verify_field_focus;
                }} : {}),
            });
            default: throw Error("Unknown fixture vendor");
        }
    };
    if ("error" in c)
        await assert.rejects(run, (e: unknown) => e instanceof AdapterError && e.message === c.error &&
            e.code === c.code && e.injection === c.injection, c.name);
    else {
        const [output, observed] = await run();
        assert.deepEqual(output, c.output, c.name);
        assert.equal(observed?.screenshot_id ?? null, c.observation, c.name);
    }
    assert.deepEqual(requests, c.requests, c.name);
    assert.deepEqual(reads, c.reads ?? [], c.name);
    assert.equal(advice.length, c.prompts ?? 0, c.name);
    assert.equal(focusChecks.length, c.focus_checks ?? 0, c.name);
}
console.log(`TypeScript: ${cases.length} fixture cases passed`);

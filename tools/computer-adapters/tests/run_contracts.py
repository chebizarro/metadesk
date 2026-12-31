"""Run both implementations against the same offline wire recordings."""
import argparse
import json
import subprocess
import sys
from dataclasses import asdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT.parent / "python"))
sys.dont_write_bytecode = True
from metadesk_computer import AdapterError, AnthropicPointer, Observation, anthropic, gemini, observe, openai


def check(case, replies):
    advice = []
    requests, reads, focus_checks = [], [], []

    def call(name, args):
        assert name == "metadesk_computer"
        index = len(requests)
        requests.append(args.copy())
        assert index < len(case["replies"]), (case["name"], requests)
        return replies[case["replies"][index]]

    def approve(request):
        advice.append(request)
        return case["approve"]

    options = {"approve": approve} if "approve" in case else {}
    if "transport" in case:
        options["transport"] = case["transport"]
    if "image_delivery" in case:
        options["image_delivery"] = case["image_delivery"]
    if "resource_reply" in case:
        def read_resource(uri):
            reads.append(uri)
            if case["resource_reply"] == "throw":
                raise OSError("MCP read failed")
            return replies[case["resource_reply"]]
        options["read_resource"] = read_resource
    adapter = {"anthropic": anthropic, "openai": openai, "gemini": gemini,
               "observe": observe}[case["vendor"]]
    if adapter is gemini:
        options["current_url"] = lambda: "https://example.org/form"
        if "host_platform" in case:
            options["host_platform"] = case["host_platform"]
    if "verify_field_focus" in case:
        def verify_field_focus(request):
            focus_checks.append(request)
            return case["verify_field_focus"]
        options["verify_field_focus"] = verify_field_focus
    shot = Observation("seen", 800, 600)
    try:
        if "observed_reply" in case:
            from metadesk_computer import parse_observe_result
            shot = parse_observe_result(replies[case["observed_reply"]]).observation
        if adapter is observe:
            view = observe(call, **options)
            output, observed = json.loads(json.dumps(asdict(view))), view.observation
        elif adapter is anthropic and "turns" in case:
            pointer, output, observed = AnthropicPointer(), [], shot
            for blocks in case["turns"]:
                results, observed = anthropic(call, blocks, observed, pointer=pointer, **options)
                output.extend(results)
        else:
            output, observed = adapter(call, case["input"], shot, **options)
        assert "error" not in case, case["name"]
        assert output == case["output"], (case["name"], output)
        assert (observed.screenshot_id if observed else None) == case["observation"], case["name"]
    except AdapterError as exc:
        assert case.get("error") == str(exc), (case["name"], str(exc))
        assert exc.code == case.get("code") and exc.injection == case.get("injection"), case["name"]
    assert requests == case["requests"], (case["name"], requests)
    assert reads == case.get("reads", []), (case["name"], reads)
    assert len(advice) == case.get("prompts", 0), case["name"]
    assert len(focus_checks) == case.get("focus_checks", 0), case["name"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--node")
    args = parser.parse_args()
    fixtures = json.loads((ROOT / "contracts.json").read_text())
    for case in fixtures["cases"]:
        check(case, fixtures["replies"])
    print(f"Python: {len(fixtures['cases'])} fixture cases passed", flush=True)
    if args.node:
        subprocess.run([args.node, str(ROOT / "contracts.mts")], check=True)
    else:
        print("TypeScript not run: provide --node with Node >=22.18")

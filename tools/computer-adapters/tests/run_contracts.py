"""Run both implementations against the same offline wire recordings."""
import argparse
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT.parent / "python"))
sys.dont_write_bytecode = True
from metadesk_computer import AdapterError, Observation, anthropic, gemini, openai


def check(case, replies):
    advice = []
    requests = []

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
    adapter = {"anthropic": anthropic, "openai": openai, "gemini": gemini}[case["vendor"]]
    if adapter is gemini:
        options["current_url"] = lambda: "https://example.org/form"
    shot = Observation("seen", 800, 600)
    try:
        output, observed = adapter(call, case["input"], shot, **options)
        assert "error" not in case, case["name"]
        assert output == case["output"], (case["name"], output)
        assert (observed.screenshot_id if observed else None) == case["observation"], case["name"]
    except AdapterError as exc:
        assert case.get("error") == str(exc), (case["name"], str(exc))
        assert exc.code == case.get("code") and exc.injection == case.get("injection"), case["name"]
    assert requests == case["requests"], (case["name"], requests)
    assert len(advice) == case.get("prompts", 0), case["name"]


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

"""--atif: a run recorded in the format benchmarks read, complete however the run ends."""
import datetime
import http.server
import json
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack

from mock_http import serve

PIKACHU = os.path.abspath(sys.argv[1])


def check(ok, message, detail=""):
    if not ok:
        raise AssertionError(f"{message}\n{detail}")
    print("ok:", message, flush=True)


def valid(t):
    """The rules of ATIF 1.7 that a wrong record would break (harbor.models.trajectories)."""
    assert set(t) <= {"schema_version", "session_id", "agent", "steps", "final_metrics"} and t["schema_version"] == "ATIF-v1.7", list(t)
    assert t["agent"]["name"] == "pikachu" and t["agent"]["version"] and t["agent"]["model_name"] == "coder", t["agent"]
    assert [s["step_id"] for s in t["steps"]] == list(range(1, len(t["steps"]) + 1)), "steps are numbered from 1"
    for s in t["steps"]:
        datetime.datetime.fromisoformat(s["timestamp"].replace("Z", "+00:00"))
        assert s["source"] in ("system", "user", "agent") and isinstance(s["message"], str), s
        only_agent = {"model_name", "reasoning_effort", "reasoning_content", "tool_calls", "metrics"}
        assert s["source"] == "agent" or not only_agent & set(s), s
        ids = {c["tool_call_id"] for c in s.get("tool_calls", [])}
        assert all(isinstance(c["arguments"], dict) and c["function_name"] for c in s.get("tool_calls", [])), s
        for r in s.get("observation", {"results": []})["results"]:
            assert r.get("source_call_id") is None or r["source_call_id"] in ids, r
    return t


class Model:
    """A Chat Completions server that says these things, one per request."""

    def __init__(self, stack, script):
        self.bodies, self.asked, model = [], 0, self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                self.send_error(404)

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                model.bodies.append(body)
                summary = body.get("tool_choice") == "none"
                model.asked += not summary
                step = "THE SUMMARY" if summary else script[min(model.asked, len(script)) - 1]
                step = {"text": step} if isinstance(step, str) else step
                delta = {"reasoning_content": step.get("thought", ""), "content": step.get("text", "")}
                if calls := step.get("calls"):
                    delta["tool_calls"] = [{"index": i, "id": f"call_{i}", "type": "function", "function": {"name": n, "arguments": json.dumps(a)}}
                                           for i, (n, a) in enumerate(calls)]
                events = [{"choices": [{"index": 0, "delta": delta, "finish_reason": "tool_calls" if calls else "stop"}]},
                          {"choices": [], "usage": {"prompt_tokens": step.get("tokens", 100), "completion_tokens": 8,
                                                    "prompt_tokens_details": {"cached_tokens": 60}}}]
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                self.wfile.write("".join(f"data: {json.dumps(e)}\n\n" for e in events).encode() + b"data: [DONE]\n\n")

        self.home = pathlib.Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="ax_atif_")))
        self.work = self.home / "work"
        self.work.mkdir()
        (self.home / "models.json").write_text(json.dumps({"providers": {"meter": {
            "api": "openai-completions", "baseUrl": serve(stack, Handler) + "/v1", "requiresKey": False, "compat": {"reasoningEffort": True},
            "models": [{"id": "coder", "contextWindow": 262144, "maxTokens": 65536, "reasoning": True,
                        "price": {"input": 1, "output": 10, "cachedInput": 0.1}}]}}}))
        self.file = self.home / "logs" / "trajectory.json"

    def start(self, *flags):
        return subprocess.Popen([PIKACHU, "-y", "--plain", "--no-mcp", "--no-undo", "--no-save", "-p", "meter", "-m", "coder", "-e", "low",
                                 "--atif", str(self.file), *flags, "--", "count the lines of a.txt"], cwd=self.work, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                env={"PATH": os.environ["PATH"], "HOME": str(self.home), "PIKACHU_MODELS_FILE": str(self.home / "models.json"),
                                     "PIKACHU_UPDATE_CHECK": "off"})

    def record(self):
        return valid(json.loads(self.file.read_text()))


def test_whole_run(stack):
    m = Model(stack, [{"thought": "look first", "text": "Reading.", "calls": [["read_file", {"path": "a.txt"}], ["bash", {"command": "exit 3"}]]},
                      {"calls": [["bash", {"command": "echo hi > b.txt; wc -l a.txt"}]]}, "Two lines."])
    (m.work / "a.txt").write_text("first line\nsecond line\n")
    p = m.start()
    out = p.communicate(timeout=60)[0]
    t = m.record()
    system, user, one, two, last = t["steps"]
    check(p.returncode == 0 and [s["source"] for s in t["steps"]] == ["system", "user", "agent", "agent", "agent"], "every step is there, once", out)
    check(system["message"].startswith("You are pikachu") and "count the lines of a.txt" in user["message"], "with what the model was told")
    check(one["reasoning_content"] == "look first" and one["message"] == "Reading." and one["reasoning_effort"] == "low" and
          [c["function_name"] for c in one["tool_calls"]] == ["read_file", "bash"], "what it thought, said and called", str(one))
    results = one["observation"]["results"]
    check("second line" in results[0]["content"] and results[1]["source_call_id"] == "call_1" and results[1]["extra"] == {"is_error": True},
          "and what came back", str(results))
    check(two["metrics"] == {"prompt_tokens": 100, "completion_tokens": 8, "cached_tokens": 60, "cost_usd": two["metrics"]["cost_usd"]} and
          abs(two["metrics"]["cost_usd"] - (40 + 6 + 80) / 1e6) < 1e-12 and two["llm_call_count"] == 1, "each step has its tokens and cost", str(two))
    check(t["final_metrics"]["total_prompt_tokens"] == 300 and t["final_metrics"]["total_steps"] == 5, "and the end has the totals", str(t["final_metrics"]))
    check({f["function"]["name"] for f in t["agent"]["tool_definitions"]} == {f["function"]["name"] for f in m.bodies[0]["tools"]}, "the tools are those it had")


def test_killed(stack):
    m = Model(stack, [{"calls": [["bash", {"command": "echo started"}]]}, {"calls": [["bash", {"command": "sleep 60"}]]}])
    p = m.start()
    for _ in range(200):
        time.sleep(0.05)
        if m.file.exists() and len(json.loads(m.file.read_text())["steps"]) == 4:
            break
    p.send_signal(signal.SIGKILL)
    p.communicate(timeout=10)
    t = m.record()
    check(len(t["steps"]) == 4 and "started" in t["steps"][2]["observation"]["results"][0]["content"] and
          t["steps"][3]["tool_calls"][0]["arguments"] == {"command": "sleep 60"}, "a run that is killed has all of it up to there", str(t["steps"])[:900])


def test_summary(stack):
    read = {"calls": [["bash", {"command": "echo data"}]]}
    m = Model(stack, [read, {**read, "tokens": 150000}, read, "done"])
    p = m.start()
    out = p.communicate(timeout=60)[0]
    t = m.record()
    said = [s["message"][:60] for s in t["steps"]]
    check(p.returncode == 0 and any("THE SUMMARY" in s["message"] and s["source"] == "system" for s in t["steps"]) and
          sum(s["source"] == "agent" for s in t["steps"]) == 4, "a summary is added, and what it replaced stays", f"{said} {out}")
    check(sum(s["metrics"]["prompt_tokens"] for s in t["steps"] if "metrics" in s) == t["final_metrics"]["total_prompt_tokens"],
          "no request's tokens are lost")


def test_unwritable(stack):
    m = Model(stack, ["done"])
    m.file = m.home / "models.json" / "x.json"  # its folder is a file
    p = m.start()
    out = p.communicate(timeout=60)[0]
    check(p.returncode == 0 and "isn't being recorded" in out, "a file that can't be written doesn't stop the run", out)


with ExitStack() as stack:
    test_whole_run(stack)
    test_killed(stack)
    test_summary(stack)
    test_unwritable(stack)
print("all ATIF tests passed")

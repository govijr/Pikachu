"""Provider configuration and Chat Completions through the real CLI and ACP loop. No live API keys."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

from mock_http import serve

PIKACHU = os.path.abspath(sys.argv[1])


def check(condition, label, detail=""):
    if not condition:
        raise AssertionError(f"{label}\n{detail}")
    print("ok:", label, flush=True)


def completion(step):
    step = {"text": step} if isinstance(step, str) else step
    events = []
    if step.get("reasoning"):
        events.append({"choices": [{"index": 0, "delta": {step.get("field", "reasoning_content"): step["reasoning"]}}]})
    if step.get("text"):
        events.append({"choices": [{"index": 0, "delta": {"content": step["text"]}}]})
    for index, (name, args) in enumerate(step.get("calls", [])):
        raw = step.get("raw", json.dumps(args))
        middle = max(1, len(raw) // 2)
        events.append({"choices": [{"index": 0, "delta": {"tool_calls": [{
            "index": index, "id": f"call_{index}", "type": "function", "function": {
                "name": name, "arguments": raw[:middle]}}]}}]})
        events.append({"choices": [{"index": 0, "delta": {"tool_calls": [{
            "index": index, "function": {"arguments": raw[middle:]}}]}}]})
    if not step.get("cut"):
        events.append({"choices": [{"index": 0, "delta": {}, "finish_reason": step.get(
            "finish", "tool_calls" if step.get("calls") else "stop")}]})
        usage_event = {"choices": [], "usage": step.get("usage", {
            "prompt_tokens": 100, "completion_tokens": 8, "prompt_tokens_details": {"cached_tokens": 60}})}
        if "completion_time" in step:
            usage_event["time_info"] = {"completion_time": step["completion_time"]}
        events.append(usage_event)
    stream = "".join("data: " + json.dumps(event) + "\n\n" for event in events)
    if not step.get("cut") and not step.get("no_done"):
        stream += "data: [DONE]\n\n"
    return stream.encode()


class Fixture:
    def __init__(self, stack, script=("done",)):
        self.bodies, self.headers, self.summaries, self.paths = [], [], [], []
        self.strict_window, self.rejected = 0, 0
        self.script = script
        fixture = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def answer(self, status, body, content_type="text/event-stream"):
                self.send_response(status)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Retry-After", "0")
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                fixture.paths.append(self.path)
                fixture.headers.append({k.lower(): v for k, v in self.headers.items()})
                self.answer(200, json.dumps({"data": [{"id": "coder"}, {"id": "other"}]}).encode(), "application/json")

            def do_POST(self):
                fixture.paths.append(self.path)
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                fixture.headers.append({k.lower(): v for k, v in self.headers.items()})
                if fixture.strict_window and prompt_size(body) + body["max_tokens"] > fixture.strict_window:
                    fixture.rejected += 1
                    msg = f"maximum context length is {fixture.strict_window} tokens"
                    return self.answer(400, json.dumps({"error": {"message": msg}}).encode(), "application/json")
                if body.get("tool_choice") == "none":
                    fixture.summaries.append(body)
                    return self.answer(200, completion("THE SUMMARY"))
                fixture.bodies.append(body)
                step = fixture.script[min(len(fixture.bodies), len(fixture.script)) - 1]
                if callable(step):
                    step = step(body)
                if isinstance(step, dict) and "http" in step:
                    return self.answer(step["http"], json.dumps(step["body"]).encode(), "application/json")
                if self.path.endswith("/responses"):
                    event = {"type": "response.completed", "response": {"output": [{
                        "type": "message", "content": [{"type": "output_text", "text": "done"}]}]}}
                    return self.answer(200, ("data: " + json.dumps(event) + "\n\n").encode())
                if self.path.endswith("/v1/messages"):
                    events = [
                        {"type": "message_start", "message": {}},
                        {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
                        {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "done"}},
                        {"type": "content_block_stop", "index": 0},
                        {"type": "message_delta", "delta": {"stop_reason": "end_turn"}}, {"type": "message_stop"}]
                    return self.answer(200, "".join("data: " + json.dumps(e) + "\n\n" for e in events).encode())
                self.answer(200, completion(step))

        self.url = serve(stack, Handler)
        self.home = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.workspace = self.home / "workspace"
        self.workspace.mkdir()
        self.env = { "PIKACHU_APPROVALS": "ask","PATH": os.environ["PATH"], "HOME": str(self.home), "PIKACHU_USAGE_LOG": "off", "PIKACHU_CACHE_WARMING": "off"}

    def configure(self, **changes):
        provider = {"api": "openai-completions", "baseUrl": self.url + "/v1", "requiresKey": False,
                    "models": [{"id": "coder", "contextWindow": 100000, "maxTokens": 4096}]}
        provider.update(changes)
        self.write_config({"providers": {"fixture": provider}})

    def write_config(self, config):
        directory = self.home / ".pikachu"
        directory.mkdir(exist_ok=True)
        (directory / "models.json").write_text(json.dumps(config))

    def run(self, *args, stdin="", prompt=True, provider="fixture", env=None):
        command = [PIKACHU, "--no-color", "--no-mcp", "--no-instructions", "--no-feedback", "--no-undo"]
        if provider:
            command += ["-p", provider]
        command += list(args)
        if prompt and not stdin:
            command += ["hello"]
        result = subprocess.run(command, cwd=self.workspace, env=env or self.env, input=stdin,
                                text=True, capture_output=True, timeout=45)
        return result.returncode, result.stdout + result.stderr


def test_native_and_protocols(stack):
    f = Fixture(stack, [{"calls": [["read_file", {"path": "a.txt"}]], "completion_time": 0.004},
                        {"text": "finished", "completion_time": 0.008}])
    f.env.update(CEREBRAS_API_KEY="FAKE", CEREBRAS_BASE_URL=f.url + "/v1")
    (f.workspace / "a.txt").write_text("evidence")
    code, out = f.run(provider="cerebras")
    check(code == 0 and len(f.bodies) == 2 and f.paths == ["/v1/chat/completions"] * 2 and
          f.bodies[0]["model"] == "inkling-2-small" and f.bodies[0]["temperature"] == 1 and
          f.bodies[0]["top_p"] == 1 and f.headers[0]["authorization"] == "Bearer FAKE" and
          "evidence" in json.dumps(f.bodies[1]["messages"]) and "1500.0 tok/s mean" in out,
          "Cerebras streams tool calls and reports mean server generation speed", out)
    for provider, prefix, model, token_field in (
        ("deepseek", "DEEPSEEK", "deepseek-flash", "max_tokens"),
        ("groq", "GROQ", "openai/gpt-oss-120b", "max_completion_tokens")):
        f = Fixture(stack)
        f.env.update({prefix + "_API_KEY": "FAKE", prefix + "_BASE_URL": f.url + "/v1/"})
        code, out = f.run(provider=provider)
        body = f.bodies[0] if f.bodies else {}
        check(code == 0 and f.paths == ["/v1/chat/completions"] and body.get("model") == model and
              f.headers[0].get("authorization") == "Bearer FAKE" and token_field in body,
              provider + " uses the shared Chat Completions adapter", out)
        check((body.get("reasoning_effort") == "high") == (provider == "groq") and
              not any(k in body for k in ("include", "store", "prompt_cache_key", "output_config")),
              provider + " sends only supported request settings", str(body)[:200])
    f = Fixture(stack)
    f.env.update(LYBER_API_KEY="FAKE", LYBER_BASE_URL=f.url + "/v1")
    code, out = f.run("-e", "medium", provider="lyber")
    body = f.bodies[0] if f.bodies else {}
    check(code == 0 and f.paths == ["/v1/chat/completions"] and body.get("model") == "deepseek-v4.1-flash-1214-abliterated" and
          f.headers[0].get("authorization") == "Bearer FAKE" and body.get("reasoning_effort") == "high" and
          body.get("stream_options") == {"include_usage": True} and "parallel_tool_calls" not in body,
          "Lyber uses Chat Completions, with medium effort sent as its high", out + json.dumps(body)[:300])
    f = Fixture(stack)
    f.env.update(LYBER_API_KEY="FAKE", LYBER_BASE_URL=f.url + "/v1")
    code, out = f.run("-m", "ergo-abliterated", provider="lyber")
    check(code == 0 and "reasoning_effort" not in f.bodies[0], "Ergo gets no effort, which it ignores", out)
    for api, path in (("openai-completions", "/chat/completions"), ("openai-responses", "/responses"),
                      ("anthropic-messages", "/v1/messages")):
        f = Fixture(stack)
        f.configure(api=api, baseUrl=f.url, headers={"X-Client": "custom"})
        code, out = f.run()
        check(code == 0 and f.paths == [path] and f.headers[0]["x-client"] == "custom",
              "configured " + api + " routes through its own protocol", out)


def test_tools_and_keys(stack):
    f = Fixture(stack, [{"reasoning": "planning", "calls": [["read_file", {"path": "a.txt"}],
                       ["read_file", {"path": "missing.txt"}]]}, "finished"])
    f.configure(requiresKey=True, apiKeyEnv="CUSTOM_TOKEN", headers={"X-Gateway-Key": "$GATEWAY_TOKEN"})
    f.env.update(CUSTOM_TOKEN="fake-custom-secret", GATEWAY_TOKEN="fake-gateway-secret")
    (f.workspace / "a.txt").write_text("FILE CONTENTS")
    f.env["PIKACHU_USAGE_LOG"] = str(f.home / "usage.jsonl")
    code, out = f.run()
    messages = f.bodies[1]["messages"] if len(f.bodies) > 1 else []
    check(code == 0 and len(f.bodies) == 2 and f.bodies[0]["max_tokens"] == 4096 and
          messages[2]["reasoning_content"] == "planning" and len(messages[2]["tool_calls"]) == 2 and
          "FILE CONTENTS" in messages[3]["content"] and messages[4]["content"].startswith("[failed]"),
          "parallel streamed tool calls replay their ids, arguments, reasoning and results", out + str(messages))
    check(all(h.get("authorization") == "Bearer fake-custom-secret" and h.get("x-gateway-key") == "fake-gateway-secret"
              for h in f.headers), "configured authentication and extra headers reach the provider")
    usage = [json.loads(line) for line in (f.home / "usage.jsonl").read_text().splitlines()]
    check(len(usage) == 2 and all(u["input"] == 40 and u["cache_read"] == 60 and u["output"] == 8 for u in usage),
          "trailing usage chunks are counted without charging cached input twice", str(usage))

    f.script = [{"calls": [["bash", {"command": "env"}]]}, "done"]
    f.bodies.clear()
    f.env["OPENAI_API_KEY"] = "fake-original-secret"
    configured = json.loads((f.home / ".pikachu/models.json").read_text())
    configured["providers"]["openai"] = {"apiKeyEnv": "REPLACEMENT_KEY"}
    f.write_config(configured)
    f.env["REPLACEMENT_KEY"] = "fake-replacement-secret"
    code, out = f.run("-y")
    content = json.dumps(f.bodies[1]["messages"])
    check(code == 0 and all(secret not in content for secret in
          ("fake-custom-secret", "fake-gateway-secret", "fake-original-secret", "fake-replacement-secret")),
          "tools inherit neither custom credentials nor built-in provider keys", out)


def test_failures_and_approvals(stack):
    for settings in ({"raw": '{"command":"touch blocked"'}, {"finish": "length"}):
        f = Fixture(stack, [{"calls": [["bash", {"command": "touch blocked"}]], **settings}, "recovered"])
        f.configure()
        code, out = f.run("-y")
        check(code == 0 and len(f.bodies) == 2 and "Not run" in f.bodies[1]["messages"][-1]["content"] and
              not (f.workspace / "blocked").exists(), "malformed or truncated tool calls never execute", out)
    f = Fixture(stack, [{"calls": [["bash", {"command": "touch blocked"}]], "cut": True}, "recovered"])
    f.configure()
    code, out = f.run("-y")
    check(code == 0 and len(f.bodies) == 2 and f.bodies[0] == f.bodies[1] and not (f.workspace / "blocked").exists(),
          "an unfinished stream is retried before any tool executes", out)

    f = Fixture(stack, [{"calls": [["write_file", {"path": "approved.txt", "content": "written"}]]}, "done"])
    f.configure()
    code, out = f.run()
    check(code != 0 and not (f.workspace / "approved.txt").exists(), "new providers use the existing approval flow", out)
    f.bodies.clear()
    code, out = f.run("-y")
    check(code == 0 and (f.workspace / "approved.txt").read_text() == "written", "approved writes complete through the new adapter", out)

    f = Fixture(stack, [{"http": 429, "body": {"error": {"type": "rate_limit_error", "message": "slow down"}}}, "done"])
    f.configure()
    code, out = f.run()
    check(code == 0 and len(f.bodies) == 2, "Chat Completions uses the existing retry policy", out)


def test_configuration_and_models(stack):
    f = Fixture(stack)
    f.configure(compat={"streamUsage": False, "systemRole": "developer", "maxTokensField": "max_completion_tokens"})
    code, out = f.run()
    body = f.bodies[0]
    check(code == 0 and "stream_options" not in body and body["messages"][0]["role"] == "developer" and
          body["max_completion_tokens"] == 4096 and "authorization" not in f.headers[0],
          "local endpoints need no dummy API key and can override compatibility settings", out)
    code, out = f.run("models", prompt=False)
    check(code == 0 and "coder" in out and "other" in out and f.paths[-1] == "/v1/models", "custom providers support pikachu models", out)

    alternate = f.home / "alternate.json"
    (f.home / ".pikachu/models.json").replace(alternate)
    f.env["PIKACHU_MODELS_FILE"] = str(alternate)
    code, out = f.run()
    check(code == 0, "PIKACHU_MODELS_FILE selects an explicit configuration file", out)
    f.env["PIKACHU_MODELS_FILE"] = str(f.home / "missing.json")
    count = len(f.paths)
    code, out = f.run()
    check(code == 1 and "cannot read provider configuration" in out and len(f.paths) == count, "missing explicit files fail before a request", out)
    del f.env["PIKACHU_MODELS_FILE"]
    f.configure(api="unsupported")
    code, out = f.run()
    check(code == 1 and "providers.fixture.api" in out and len(f.paths) == count, "invalid config has an actionable error", out)
    f.configure(requiresKey=True, apiKeyEnv="MISSING_CUSTOM_KEY")
    code, out = f.run()
    check(code == 1 and "set MISSING_CUSTOM_KEY" in out and len(f.paths) == count, "custom API keys are required when configured", out)

    f = Fixture(stack)
    f.configure(models=[{"id": "coder", "contextWindow": 32768}])
    code, out = f.run()
    check(code == 0 and f.bodies[0]["max_tokens"] == 8192,
          "without maxTokens, the output limit stays well inside a small context window", out + str(f.bodies[:1])[:200])

    f = Fixture(stack)
    f.configure(api="anthropic-messages", baseUrl=f.url, models=[{"id": "kimi"}])
    code, out = f.run()
    body, headers = f.bodies[0], f.headers[0]
    check(code == 0 and "fallbacks" not in body and "anthropic-beta" not in headers and "cache_control" in body,
          "other anthropic-messages services get no Anthropic-only betas", out + str(body)[:200])
    f.configure(api="anthropic-messages", baseUrl=f.url, models=[{"id": "kimi"}],
                compat={"cacheControl": False, "thinking": False, "effort": False})
    code, out = f.run()
    body = f.bodies[-1]
    check(code == 0 and not {"cache_control", "thinking", "output_config"} & set(body),
          "anthropic-messages compat turns off caching, thinking and effort", out + str(body)[:200])


def test_earlier_reasoning(stack):
    read = {"calls": [["read_file", {"path": "a.txt"}]]}

    def replayed(script, compat=None):
        f = Fixture(stack, script)
        f.configure(**({"compat": compat} if compat else {}))
        (f.workspace / "a.txt").write_text("evidence")
        code, out = f.run()
        names = ("reasoning_content", "reasoning", "reasoning_text", "reasoning_field")
        return code, out, f, [[{k: m[k] for k in names if k in m} for m in b["messages"] if m["role"] == "assistant"]
                              for b in f.bodies]

    code, out, f, sent = replayed([{"reasoning": "one", **read}, {"reasoning": "two", **read}, "done"])
    check(code == 0 and sent[-1] == [{"reasoning_content": "one"}, {"reasoning_content": "two"}],
          "a server nothing is known about gets the model's earlier reasoning back", out + str(sent))
    first, last = (json.dumps(b["messages"]) for b in (f.bodies[1], f.bodies[2]))
    check(last.startswith(first[:-1]), "and each request starts with all of the one before, so it can be cached")
    ids = {(h.get("x-session-id"), h.get("x-session-affinity")) for h in f.headers}
    check(len(ids) == 1 and all(next(iter(ids))), "every request names the conversation, for routers", str(ids))
    code, out, f, sent = replayed([{"reasoning": "one", "field": "reasoning", **read}, "done"])
    check(code == 0 and sent[-1] == [{"reasoning": "one"}], "reasoning goes back in the field it came in", out + str(sent))
    code, out, f, sent = replayed([{"reasoning": "one", "field": "reasoning", **read}, "done"], {"reasoningField": "reasoning_content"})
    check(code == 0 and sent[-1] == [{"reasoning_content": "one"}], "or the one models.json names", out + str(sent))
    code, out, f, sent = replayed([{"reasoning": "one", **read}, "done"], {"reasoningReplay": False})
    check(code == 0 and sent[-1] == [{}], "reasoningReplay false leaves it out", out + str(sent))

    refusal = {"http": 400, "body": {"error": {"message": "'messages.2' : property 'reasoning_content' is unsupported"}}}
    code, out, f, sent = replayed([{"reasoning": "one", **read}, refusal, {"reasoning": "two", **read}, "done"])
    check(code == 0 and [len(s) and s[0] for s in sent] == [0, {"reasoning_content": "one"}, {}, {}] and
          out.count("doesn't take a model's earlier reasoning back") == 1,
          "a server that refuses it is asked again without it, once", out + str(sent))


def test_output_by_model(stack):
    def shown(model):
        f = Fixture(stack, [{"calls": [["bash", {"command": "seq 1 3600"}]]}, "done"])
        f.configure(models=[{"id": model}])
        code, out = f.run("-y")
        check(code == 0, "a long command ran", out)
        return f.bodies[1]["messages"][3]["content"]

    whole, cut = shown("vendor/GLM-5.3-Flash"), shown("vendor/unknown-1")
    check("truncated" not in whole and "\n1800\n" in whole, "open models it knows are shown up to 20,000 characters", whole[-300:])
    check("characters truncated" in cut and "\n1800\n" not in cut and len(cut) < 11000, "and others 10,000", cut[-300:])


def test_several_images(stack):
    def png(color):
        chunk = lambda kind, data: struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
        return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 8, 8, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress((b"\0" + bytes(color) * 8) * 8)) + chunk(b"IEND", b""))

    look = [{"calls": [["read_file", {"path": f"{name}.png"}]]} for name in ("a", "b", "c", "a")]
    f = Fixture(stack, look + ["done"])
    f.configure(models=[{"id": "coder", "images": True}])
    for name, color in (("a", (255, 0, 0)), ("b", (0, 255, 0)), ("c", (0, 0, 255))):
        (f.workspace / f"{name}.png").write_bytes(png(color))
    code, out = f.run()
    sent = [json.dumps(b["messages"]).count('"image_url": {') for b in f.bodies]
    check(code == 0 and sent == [0, 1, 2, 3, 3], "a model that opens three images has all three, once each", f"{sent} {out}")
    check("still shown above" in json.dumps(f.bodies[-1]["messages"]), "and hears that one it opens again is still there")


def prompt_size(body):
    return len(json.dumps([body["messages"], body["tools"]])) // 4


def strict_window_probe(stack, usage):
    """Replay an identical workload against any build with no external provider."""
    def step(i):
        def reply(body):
            tokens = {"prompt_tokens": prompt_size(body), "completion_tokens": 20} if usage else {}
            return {"calls": [["bash", {"command": f"seq {i}000 {i}917; echo end {i}"}]], "usage": tokens}
        return reply

    f = Fixture(stack, [step(i) for i in range(10, 36)] + ["done"])
    f.strict_window = 49152
    f.configure(models=[{"id": "coder", "contextWindow": f.strict_window, "maxTokens": 40000}])
    code, _ = f.run("-y", "--max-turns", "30")
    return dict(usage=usage, exit=code, replies=len(f.bodies), rejected=f.rejected, summaries=len(f.summaries))


def test_budgets(stack):
    for usage in (True, False):
        trial = strict_window_probe(stack, usage)
        check(trial["exit"] == 0 and trial["replies"] == 27 and trial["rejected"] == 0 and trial["summaries"] > 0,
              "strict server accepts every request with usage=" + str(usage), str(trial))
    f = Fixture(stack, [{"calls": [["bash", {"command": f"seq {i}000 {i}900"}]], "usage": {}}
                        for i in range(10, 22)] + [{"text": "done", "usage": {}}])
    f.configure(models=[{"id": "coder", "contextWindow": 49152, "maxTokens": 40000}])
    f.env["PIKACHU_USAGE_LOG"] = str(f.home / "usage")
    code, out = f.run("-y", "--atif", str(f.home / "trace"), "-e", "max")
    rows = [json.loads(line) for line in (f.home / "usage").read_text().splitlines()]
    steps = json.loads((f.home / "trace").read_text())["steps"]
    check(code == 0 and len(f.summaries) >= 1 and len(rows) == len(f.bodies) + len(f.summaries),
          "missing usage still triggers compaction and records requests", out[-500:])
    check(all(r["effective_effort"] is None and r["effort"] == "max" for r in rows) and
          not any("reasoning_effort" in s for s in steps), "omitted effort is not attributed to the model")
    check(all(r["input"] == 0 and r["output"] == 0 for r in rows if r["kind"] == "reply"),
          "estimated tokens never appear as billed tokens")
    check(any(b["max_tokens"] < 40000 for b in f.bodies) and
          all(len(json.dumps([b["messages"], b["tools"]])) // 4 + b["max_tokens"] <= 49152
              for b in f.bodies + f.summaries), "the output budget leaves space for the input")
    f = Fixture(stack)
    f.env.update(LYBER_API_KEY="FAKE", LYBER_BASE_URL=f.url + "/v1", PIKACHU_USAGE_LOG=str(f.home / "usage"))
    code, out = f.run("-e", "medium", provider="lyber")
    row = json.loads((f.home / "usage").read_text())
    check(code == 0 and row["effective_effort"] == "high" and row["effort"] == "medium", "effort aliases are logged separately")


def test_small_window(stack):
    """What a small local model does: long outputs until the window is nearly full, compacted late, the latest kept."""
    def step(i):
        def reply(body):
            size = len(json.dumps(body["messages"]) + json.dumps(body["tools"])) // 4
            return {"calls": [["bash", {"command": f"seq {i}000 {i}900; echo end {i}"}]],
                    "usage": {"prompt_tokens": size, "completion_tokens": 20}}
        return reply

    f = Fixture(stack, [step(i) for i in range(10, 36)] + ["done"])
    f.configure(models=[{"id": "coder", "contextWindow": 49152, "maxTokens": 4096}])
    code, out = f.run("-y")
    size = lambda body: len(json.dumps(body["messages"]) + json.dumps(body["tools"])) // 4
    check(code == 0 and len(f.summaries) == 1, "a small window is compacted once here", f"{len(f.summaries)} {out[-2000:]}")
    largest = max(map(size, f.bodies))
    check(26000 < largest < 33500, "and later than half of it", str(largest))
    after = next(b["messages"] for b in f.bodies if "THE SUMMARY" in json.dumps(b["messages"]))
    kept = [m["content"] for m in after if m["role"] == "tool"]
    summed = [m["content"] for m in f.summaries[0]["messages"] if m["role"] == "tool"]
    ends = [int(r.split("end ")[1].split()[0]) for r in summed + kept]
    check(len(kept) >= 2 and ends == list(range(10, 10 + len(ends))), "the latest results stay word for word, the rest is summarized", str(ends))
    roles = [m["role"] for m in after]
    check(roles[:2] == ["system", "user"] and roles[2:] == ["assistant", "tool"] * len(kept), "each with its call", str(roles))
    check("[pikachu folded" not in json.dumps([b["messages"] for b in f.bodies]), "nothing folds in a small window")


def test_folding_by_price(stack):
    def folded(price, **model):
        f = Fixture(stack, [{"calls": [["bash", {"command": f"seq 1 2000; echo end {i}"}]]} for i in range(10)] + ["done"])
        f.configure(models=[{"id": "coder", **({"price": price} if price else {}), **model}])
        code, out = f.run("-y")
        results = [m["content"] for m in f.bodies[-1]["messages"] if m["role"] == "tool"]
        check(code == 0 and len(results) == 10, "ten commands ran", out)
        return [r.startswith("[pikachu folded this older result") for r in results], out

    marks, out = folded({"input": 0.15, "output": 0.5, "cachedInput": 0.03})
    check(marks == [True] * 6 + [False] * 4 and "$" in out, "older results fold where re-reading them costs much", str(marks) + out)
    marks, out = folded({"input": 0.13, "output": 0.59, "cachedInput": 0.002})
    check(not any(marks), "and stay whole where re-reading them costs next to nothing", str(marks) + out)
    marks, out = folded(None)
    check(not any(marks), "nor on a server of the user's own, whose tokens are free", str(marks) + out)
    marks, out = folded({"input": 0.15, "output": 0.5, "cachedInput": 0.03}, contextWindow=49152)
    check(not any(marks), "nor in a small window, at any price", str(marks) + out)


def test_resume_compaction_and_acp(stack):
    f = Fixture(stack, [{"text": "first", "reasoning": "private planning"}, "second", "third"])
    f.configure(models=[{"id": "coder", "maxTokens": 4096}, {"id": "other", "maxTokens": 2048}])
    code, out = f.run()
    check(code == 0, "a Chat Completions session is saved", out)
    code, out = f.run("-c")
    check(code == 0 and any(m.get("reasoning_content") == "private planning" for m in f.bodies[-1]["messages"]),
          "resumed sessions restore reasoning and conversation history", out)
    code, out = f.run("-c", "-m", "other")
    check(code == 0 and f.bodies[-1]["max_tokens"] == 2048 and not any("reasoning_content" in m for m in f.bodies[-1]["messages"]),
          "model changes apply limits and leave out another model's reasoning", out)
    code, out = f.run("-c", stdin="/compact\nnext\n")
    check(code == 0 and len(f.summaries) == 1 and "THE SUMMARY" in json.dumps(f.bodies[-1]["messages"]) and
          "THE SUMMARY" not in out, "manual compaction summarizes and restores Chat Completions history", out)

    f = Fixture(stack, [{"calls": [["read_file", {"path": "a.txt"}]]},
                        {"calls": [["read_file", {"path": "a.txt"}]], "usage": {"prompt_tokens": 90000, "completion_tokens": 8}}, "done"])
    f.configure()
    (f.workspace / "a.txt").write_text("test")
    code, out = f.run()
    check(code == 0 and len(f.summaries) == 1, "configured context limits trigger automatic compaction", out)
    f.script = [{"calls": [["read_file", {"path": "a.txt"}]]},
                {"calls": [["read_file", {"path": "a.txt"}]], "usage": {"prompt_tokens": 90000, "completion_tokens": 8}}, "done"]
    f.bodies.clear()
    code, out = f.run(env={**f.env, "PIKACHU_COMPACT_AT": "95%"})
    check(code == 0 and len(f.summaries) == 1 and len(f.bodies) == 3, "PIKACHU_COMPACT_AT moves where compaction starts", out)
    f.bodies.clear()
    code, out = f.run("--compact-at", "60000", env={**f.env, "PIKACHU_COMPACT_AT": "95%"})
    check(code == 0 and len(f.summaries) == 2, "--compact-at takes a number of tokens and wins over the variable", out)
    code, out = f.run(env={**f.env, "PIKACHU_COMPACT_AT": "120"})
    check(code == 2 and "PIKACHU_COMPACT_AT" in out, "an invalid compaction setting is refused", out)

    f = Fixture(stack)
    f.configure(models=[{"id": "coder", "maxTokens": 4096}, {"id": "other", "maxTokens": 2048}])
    # ACP imports a different provider file from the login shell after initial credential filtering.
    shell_config = f.home / "from-login-shell.json"
    (f.home / ".pikachu/models.json").replace(shell_config)
    (f.home / ".profile").write_text("export PIKACHU_MODELS_FILE='" + str(shell_config) + "'\n")
    proc = subprocess.Popen([PIKACHU, "-p", "fixture", "--no-undo", "acp"], cwd=f.workspace,
                            env={**f.env, "SHELL": "/bin/sh"}, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, bufsize=1)
    try:
        def call(ident, method, params):
            proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": ident, "method": method, "params": params}) + "\n")
            proc.stdin.flush()
            for line in proc.stdout:
                message = json.loads(line)
                if message.get("id") == ident:
                    return message
            raise AssertionError("ACP exited: " + proc.stderr.read())
        call(1, "initialize", {"protocolVersion": 1})
        session = call(2, "session/new", {"cwd": str(f.workspace), "mcpServers": []})["result"]
        check([m["value"] for m in session["configOptions"][0]["options"]] == ["coder", "other"],
              "ACP exposes configured models")
        call(3, "session/set_config_option", {"sessionId": session["sessionId"], "configId": "model", "value": "other"})
        reply = call(4, "session/prompt", {"sessionId": session["sessionId"], "prompt": [{"type": "text", "text": "hi"}]})
        check("result" in reply and f.bodies[0]["model"] == "other" and f.bodies[0]["max_tokens"] == 2048,
              "ACP model selection uses the shared adapter and configured limits", str(reply))
    finally:
        proc.stdin.close()
        proc.wait(timeout=10)


with contextlib.ExitStack() as stack:
    if "--probe" in sys.argv:
        for usage in (True, False):
            print(json.dumps(strict_window_probe(stack, usage)))
        sys.exit(0)
    test_native_and_protocols(stack)
    test_tools_and_keys(stack)
    test_earlier_reasoning(stack)
    test_several_images(stack)
    test_folding_by_price(stack)
    test_small_window(stack)
    test_budgets(stack)
    test_output_by_model(stack)
    test_failures_and_approvals(stack)
    test_configuration_and_models(stack)
    test_resume_compaction_and_acp(stack)
print("all Chat Completions tests passed")

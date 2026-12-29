"""Paired macOS smoke benchmark. Uses the CLIs' own signed-in accounts and consumes plan quota."""
import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parent / "glm-5.3-flash/tasks-hard"
TASKS = ["rate_fix", "lru_ttl", "refactor_statsapp", "expr_eval", "formula", "mdtable"]
MODEL = "gpt-6.3-astra"


def run(exe, task, timeout, candidate):
    pi = exe.name == "pi"
    version = subprocess.check_output([str(exe), "--version"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="pikachu-pair-") as tmp:
        root = Path(tmp).resolve()
        work = root / "work"
        shutil.copytree(task, work, ignore=shutil.ignore_patterns("verify.sh", "__pycache__"))
        prompt = (task / "README.md").read_text()
        env = {"PATH": os.environ["PATH"], "HOME": str(Path.home()), "TMPDIR": str(root),
               "PIKACHU_USAGE_LOG": str(root / "usage"), "PIKACHU_UPDATE_CHECK": "off",
               "PIKACHU_CACHE_WARMING": "off", "PI_SKIP_VERSION_CHECK": "1"}
        if pi:
            flags = ["-p", "--mode", "json", "--no-session", "--no-extensions", "--no-mcp", "--no-skills",
                     "--no-prompt-templates", "--provider", "openai", "--model", MODEL, "--thinking", "medium"]
        else:
            flags = ["-y", "--no-mcp", "--no-save", "--no-undo", "--no-instructions", "--no-team",
                     "-p", "chatgpt", "-m", MODEL, "-e", "medium"]
            if candidate:
                flags += ["--deadline", str(timeout)]
        # Restrict writes to the disposable directory and CLI sign-in state. The verifier also runs offline.
        profile = f'(version 1)(allow default)(deny file-write*)(allow file-write* (subpath "{root}") (literal "/dev/null"))'
        locks = ([".pi/agent/trust.json.lock", ".pi/agent/auth.json.lock", ".pi/agent/auth.json"]
                 if pi else [".pikachu/chatgpt.lock", ".pikachu/chatgpt.json"])
        auth = ''.join(f'(allow file-write* (subpath "{Path.home() / p}"))' for p in locks)
        start = time.monotonic()
        p = subprocess.Popen(["sandbox-exec", "-p", profile + auth, str(exe), *flags, "--", prompt],
                             env=env, cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True)
        expired = False
        try:
            out = p.communicate(timeout=timeout)[0]
        except subprocess.TimeoutExpired:
            expired = True
            os.killpg(p.pid, signal.SIGKILL)
            out = p.communicate()[0]
        seconds = round(time.monotonic() - start, 2)
        rows = []
        if pi:
            for line in out.splitlines():
                try:
                    event = json.loads(line)
                except ValueError:
                    continue
                if event.get("type") == "message_end" and event["message"].get("role") == "assistant":
                    rows.append(event["message"].get("usage", {}))
        elif (root / "usage").exists():
            rows = [json.loads(x) for x in (root / "usage").read_text().splitlines()]
        try:
            result = subprocess.run(["sandbox-exec", "-p", profile + "(deny network*)", "/bin/bash", str(task / "verify.sh")],
                                    cwd=work, env=env, capture_output=True, timeout=30)
            passed = result.returncode == 0
        except subprocess.TimeoutExpired:
            passed = False
        no_response = not expired and not passed and not any(r.get("output") for r in rows)
        details = {"no_output": no_response}
        if no_response:
            # Never persist prompts, assistant text, credentials or command output.
            details["http_statuses"] = [r["status"] for r in rows if r.get("status")]
            details["error_kind"] = next((k for k in ("rate limit", "usage limit", "SSL", "network error", "timed out",
                                                         "connection error", "quota", "overloaded", "unauthorized")
                                          if k.lower().encode() in out.lower()), "unknown")
        if candidate and rows:
            details.update({k: rows[-1].get(k) for k in ("effective_effort", "stall_hints", "deadline_hints", "tool_failures")})
            details["compactions"] = sum(r.get("kind") == "summary" for r in rows)
        return dict(**details, task=task.name, harness="pi" if pi else "pikachu", version=version, model=MODEL,
                    effort="medium", timeout_s=timeout, seconds=seconds, exit=p.returncode, timeout=expired,
                    verified=passed, requests=len(rows), output=sum(r.get("output", 0) for r in rows),
                    input=sum(sum(r.get(k, 0) for k in ("input", "cacheRead", "cacheWrite", "cache_read", "cache_write")) for r in rows))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--candidate", type=Path)
    parser.add_argument("--pi", action="store_true")
    parser.add_argument("--tasks", nargs="+", choices=TASKS, default=TASKS)
    parser.add_argument("--timeout", type=int, default=150)
    args = parser.parse_args()
    if not (args.pi or args.baseline or args.candidate) or args.timeout <= 0:
        parser.error("Choose at least one harness and use a positive timeout.")
    if args.pi and not shutil.which("pi"):
        parser.error("Install the Pi CLI or add it to PATH.")
    agents = [(args.baseline, False), (Path(shutil.which("pi")) if args.pi else None, False), (args.candidate, True)]
    for index, name in enumerate(args.tasks):
        for path, candidate in agents[::(-1 if index % 2 else 1)]:
            if path:
                row = run(path.absolute(), ROOT / name, args.timeout, candidate)
                print(json.dumps(row), flush=True)
                if row["no_output"]:
                    raise SystemExit("No model output. Check provider health before continuing.")

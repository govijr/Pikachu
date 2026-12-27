"""The finish check: a reviewer that can only read compares the result with the request before a turn ends."""
import json
import os
import pathlib
import re
import subprocess
import tempfile
from contextlib import ExitStack

import cli_test as fixture


def check(ok, message, detail=""):
    if not ok:
        raise AssertionError(f"{message}\n{detail}")
    print("ok:", message)


def said(body): return json.dumps(body["messages"])
def reviewing(body): return "Someone else has finished a piece of work here" in json.dumps(body["messages"][0])


def run(agent, reviewer, *flags, prompt="write a.txt with the number 1", env=None):
    """Each list is what one of the two says, request by request."""
    asked = {"agent": [], "reviewer": []}

    def answer(body):
        who = "reviewer" if reviewing(body) else "agent"
        asked[who].append(body)
        script = {"agent": agent, "reviewer": reviewer}[who]
        return script[min(len(asked[who]), len(script)) - 1]

    api = fixture.Api([answer])
    log = pathlib.Path(fixture.work, "usage.jsonl")
    log.unlink(missing_ok=True)
    p = subprocess.run([fixture.AX, "-y", "--no-save", "--no-undo", *flags, prompt], cwd=fixture.ws, stdin=subprocess.DEVNULL, timeout=60,
                       env={**api.env, "PIKACHU_USAGE_LOG": str(log), **(env or {})}, capture_output=True, text=True)
    out = p.stdout + p.stderr
    check(p.returncode == 0, "  it finishes", out)
    return asked["agent"], asked["reviewer"], out, [json.loads(line) for line in log.read_text().splitlines()]


def bash(command): return ["bash", {"command": command}]


def test_all():
    a = pathlib.Path(fixture.ws, "a.txt")
    wrong, right = [bash("echo 2 > a.txt")], [bash("echo 1 > a.txt")]
    missing = '"the number 1": a.txt has 2; cat a.txt\nNOT DONE'

    agent, reviewer, out, usage = run([wrong, "I wrote it.", right, "Now it has 1."], [[bash("cat a.txt")], missing, "DONE"], "--finish-check")
    check(a.read_text() == "1\n" and len(agent) == 4 and len(reviewer) == 3, "what a reviewer finds is fixed, and checked again", out)
    first = said({"messages": reviewer[0]["messages"]})
    check("write a.txt with the number 1" in first and "echo 2 > a.txt" in first and "I wrote it." in first, "it gets the request, the calls and the reply", first)
    check({t["name"] for t in reviewer[0]["tools"]} == {"read_file", "search", "bash"}, "and only tools to look with", str(reviewer[0]["tools"])[:300])
    told = said(agent[2])
    check("a.txt has 2" in told and "may be mistaken" in told, "the agent hears what is missing, and to check it", told[-600:])
    check("nothing is missing" in out and out.rstrip().count("Now it has 1.") == 1, "the user sees it happen", out)
    check([u.get("role") for u in usage].count("finish-check") == 3 and "7 requests" not in out, "its requests are logged as its own", str([u.get("role") for u in usage]))

    a.unlink()
    agent, reviewer, out, _ = run([wrong, "Done."], [[bash("echo 1 > a.txt")], "DONE"], "--finish-check")
    result = said(reviewer[1])
    check("may only read" in result and a.read_text() == "2\n", "a reviewer can't change anything", result[-400:])

    agent, reviewer, out, _ = run([wrong, "Done.", wrong, "Still done.", wrong, "Really."], [missing], "--finish-check")
    check(len(reviewer) == 2 and len(agent) == 6, "it gives up after two", f"{len(reviewer)} {len(agent)} {out}")
    agent, reviewer, out, _ = run([wrong, "Done.", "It says 1 where you asked for it."], [missing], "--finish-check")
    check(len(reviewer) == 1 and len(agent) == 3, "and doesn't look again if nothing was done since", f"{len(reviewer)} {len(agent)}")

    look = [bash("cat a.txt")]
    agent, reviewer, out, _ = run([wrong, "Done.", right, "Now it has 1."], [look] * 8 + [missing, "DONE"], "--finish-check")
    check(len(agent) == 4 and "That was your last look" in said(reviewer[8]) and a.read_text() == "1\n", "one that only looks is asked for its verdict", out)
    agent, reviewer, out, _ = run([wrong, "Done."], [look], "--finish-check")
    check(len(agent) == 2 and len(reviewer) == 9 and "no verdict" in out, "and is left at that if it goes on looking", f"{len(reviewer)} {out}")

    agent, reviewer, _, _ = run([[bash("ls")], "Two files."], ["DONE"], "--finish-check", prompt="how many files are here?")
    check(not reviewer, "a question isn't checked")
    agent, reviewer, _, _ = run([wrong, "Done."], [missing])
    check(not reviewer, "nor is anything unless it's asked for")
    agent, reviewer, _, _ = run([wrong, "Done."], ["DONE"], env={"PIKACHU_FINISH_CHECK": "on"})
    check(len(reviewer) == 1, "the environment can ask for it too")
    agent, reviewer, out, usage = run([wrong, "Done."], [{"tokens": 100000, "do": "DONE"}], "--finish-check", "--finish-check-model", "claude-opus-5-5", "-m", "claude-sonnet-5-5")
    check({b["model"] for b in agent} == {"claude-sonnet-5-5"} and {b["model"] for b in reviewer} == {"claude-opus-5-5"} and
          "with claude-opus-5-5" in out, "the reviewer can be another model", out)
    check([u["model"] for u in usage if u.get("role") == "finish-check"] == ["claude-opus-5-5"], "and its cost is logged as that model's", str(usage))
    spent = sum(u["cost_usd"] for u in usage)
    shown = re.search(r"\$([\d.]+)\s*$", out)
    check(spent > 0 and shown and abs(float(shown[1]) - spent) < 0.0006, "and counted in what the turn cost", f"{spent} {out}")
    agent, reviewer, out, _ = run([wrong, "Done."], [400], "--finish-check")
    check("Done." in out, "a check that fails doesn't stop the turn from ending", out)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ax_finish_") as work, ExitStack() as servers:
        fixture.work = os.path.realpath(work)
        fixture.ws = str(pathlib.Path(fixture.work, "ws"))
        fixture.servers = servers
        servers.callback(fixture.stop_left)
        pathlib.Path(fixture.ws).mkdir()
        test_all()
    print("all finish check tests passed")

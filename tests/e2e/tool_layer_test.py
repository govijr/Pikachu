"""The tool layer as a model meets it: commands that run at the same time, arguments with other names, and more_tools."""
import json
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack

import cli_test as fixture

# Says it is here, then waits for the others: this only ends well if they all run at the same time.
MEET = """import pathlib, sys, time
me, others = sys.argv[1], sys.argv[2:]
pathlib.Path(me).write_text("here")
end = time.time() + 10
while not all(pathlib.Path(o).exists() for o in others):
    if time.time() > end: sys.exit(me + " waited in vain")
    time.sleep(0.02)
print(me, "met", *others)
"""


def check(ok, message, detail=""):
    if not ok:
        raise AssertionError(f"{message}\n{detail}")
    print("ok:", message)


def text(result):
    c = result["content"]
    return c if isinstance(c, str) else "\n".join(b.get("text", "") for b in c)


def bash(command, **more): return ["bash", {"command": command, **more}]


def start(api, *flags):
    pathlib.Path(fixture.ws, "meet.py").write_text(MEET)
    env = {**api.env, "PIKACHU_USAGE_LOG": f"{fixture.work}/usage.jsonl"}
    return subprocess.Popen([fixture.AX, "-y", "--no-instructions", *flags, "go"], cwd=fixture.ws, env=env, stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def run(script, *flags):
    api = fixture.Api(script)
    p = start(api, *(flags or ("--no-save", "--no-undo")))
    out, _ = p.communicate(timeout=60)
    fixture.note_left(out)
    check(p.returncode == 0, "it finishes", out)
    return api, [text(r) for r in api.results()], out


def usage(): return json.loads(pathlib.Path(fixture.work, "usage.jsonl").read_text().splitlines()[-1])


def test_commands_together():
    api, results, out = run([[bash("python3 meet.py a b c", parallel=True), bash("python3 meet.py b a c", parallel=True), bash("python3 meet.py c a b", parallel=True)], "done"])
    check([r.splitlines()[0] for r in results] == ["a met b c", "b met a c", "c met a b"], "commands in a reply run together, results in order", str(results))
    check(usage()["parallel_commands"] == 2, "and the usage log counts them", str(usage()))
    told = ["files changed while these commands ran" in r for r in results]
    check(told == [False, False, True] and all(f"new {f}" in results[2] for f in "abc"), "what they changed is told once, with the last", str(results))
    check(out.index("a met") < out.index("meet.py b a c") < out.index("b met"), "each is shown with its own output", out)


def test_order_is_kept():
    writer = """python3 -c 'import time; time.sleep(.2); open("out","w").write("ok")'"""
    reader = """python3 -c 'print(open("out").read())'"""
    _, results, _ = run([[bash(writer), bash(reader)], "done"])
    check(results[1].startswith("ok") and usage()["parallel_commands"] == 0, "dependent scripts are serialized")
    api, results, _ = run([[bash("exit 7")]] * 3 + ["done"], "--no-save", "--no-undo", "--deadline", "120")
    check("Time budget" in str(api.bodies[0]) and "failed three times" in str(api.bodies[-1]) and
          usage()["stall_hints"] == 1 and usage()["tool_failures"] == 3, "stall and budget reach the model", str(results))

    api, results, _ = run([[bash("echo one > f"), bash("cat f"), bash("mkdir d"), bash("python3 -c 'import os; print(os.path.isdir(\"d\"))'"),
                            ["write_file", {"path": "w.txt", "content": "written\n"}], bash("python3 -c 'print(open(\"w.txt\").read())'")], "done"])
    check(results[1].startswith("one") and results[3].startswith("True") and results[5].startswith("written"),
          "steps that others may need are done first", str(results))
    check(usage()["parallel_commands"] == 0, "so none of these overlap")
    api, results, _ = run([[bash("python3 -c 'raise SystemExit(3)'"), bash("python3 -c 'print(5)'"), bash("python3 nothing.py")], "done"])
    check("[exit code: 3]" in results[0] and results[1].startswith("5") and "nothing.py" in results[2], "one that fails doesn't stop the others", str(results))


def test_script():
    code = """const all = await Promise.all([tools.bash("python3 meet.py x y"), tools.bash("python3 meet.py y x")]);
              await tools.bash({cmd: "echo z > z"});
              text(all.map(r => r.output.split("\\n")[0]).join("|"), (await tools.edit_file({path: "z", old_string: "z", new_string: "Z"})).ok);"""
    api, results, _ = run([[["more_tools", {"tool": "exec", "input": {"code": code}}]], "done"])
    check("x met y|y met x" in results[0] and "true" in results[0], "Promise.all in a script runs commands together", results[0])


def test_undo():
    root = pathlib.Path(fixture.ws)
    (root / "mine.txt").write_text("mine\n")
    api, results, out = run([[bash("python3 meet.py u v", parallel=True), bash("python3 meet.py v u", parallel=True)], "done"], "--no-save")
    check((root / "u").exists() and (root / "v").exists() and "2 files changed" in out, "both changes are counted", out)
    p = subprocess.run([fixture.AX, "undo", "-y"], cwd=root, env=api.env, capture_output=True, text=True, timeout=30)
    check(not (root / "u").exists() and not (root / "v").exists() and (root / "mine.txt").exists(), "one undo takes both back", p.stdout + p.stderr)


def test_interrupt():
    root = pathlib.Path(fixture.ws)
    wait = "python3 -c 'import os,time; open(\"{0}\",\"w\").write(str(os.getpid())); time.sleep(60)'"
    api = fixture.Api([[bash(wait.format("p1"), parallel=True), bash(wait.format("p2"), parallel=True), bash("python3 -c 'print(1)' > after")], "done"])
    p = start(api, "--no-undo")
    end = time.time() + 15
    while not all((root / f).exists() and (root / f).read_text() for f in ("p1", "p2")):
        check(time.time() < end, "both start") if time.time() >= end else time.sleep(0.05)
    p.send_signal(signal.SIGINT)
    out, _ = p.communicate(timeout=20)
    check(p.returncode == 130, "Ctrl-C ends the turn", f"{p.returncode} {out}")
    time.sleep(0.2)
    for f in ("p1", "p2"):
        try:
            os.kill(int((root / f).read_text()), 0)
            alive = True
        except ProcessLookupError:
            alive = False
        check(not alive, f"{f} was stopped")
    check(not (root / "after").exists(), "and what came after them didn't run")
    saved = [json.loads(line) for f in pathlib.Path(fixture.work, "home/.pikachu/sessions").glob("*.jsonl") for line in open(f)]
    ended = [text(r["block"]) for r in saved if r["type"] == "result"]
    check(len(ended) == 3 and "interrupted by user" in ended[0] and "interrupted by user" in ended[1] and ended[2].startswith("Not run"),
          "every call has its result in the saved conversation", str(ended))


def test_arguments():
    root = pathlib.Path(fixture.ws)
    (root / "a.txt").write_text("one\ntwo\nthree\n")
    api, results, _ = run([[["read_file", {"file_path": "a.txt"}], ["edit_file", {"file_path": "a.txt", "old_string": "two", "new_string": "TWO"}],
                            ["edit_file", {"path": "a.txt", "edits": [{"oldText": "one", "newText": "ONE"}, {"oldText": "three", "newText": "THREE"}]}],
                            bash("echo hi", description="Says hi", timeout=5), ["bash", {"cmd": "pwd", "workdir": "/"}],
                            ["read_file", {}], bash("echo hi", shell="zsh")], "done"])
    check((root / "a.txt").read_text() == "ONE\nTWO\nTHREE\n" and "one" in results[0] and "+    2\tTWO" in results[1],
          "names from other harnesses work", str(results))
    check("2 replacements" in results[2] and results[3].strip() == "hi", "several edits in one call, and a described command", str(results))
    check("Not run" in results[4] and "workdir" in results[4], "a folder that would be ignored stops the command", results[4])
    check('missing "path"' in results[5] and "path (string, required)" in results[5], "an error says what the tool takes", results[5])
    check(results[6].startswith("hi") and 'no argument "shell", so it was ignored' in results[6], "nothing is ignored in silence", results[6])
    sent = [b["input"] for m in api.bodies[-1]["messages"] for b in m["content"] if isinstance(b, dict) and b.get("type") == "tool_use"]
    check(sent[0] == {"path": "a.txt"}, "the model sees its call with the tool's own names", str(sent[0]))


def test_more_tools():
    root = pathlib.Path(fixture.ws)
    (root / "n.txt").write_text("needle\n")
    calls = [["more_tools", {"tool": "search", "input": {"query": "needle"}}], ["more_tools", {"tool": "search"}], ["more_tools", {"tool": "nope"}],
             ["more_tools", {"tool": "web_search", "input": {}}]]
    api, results, out = run([calls, "done"])
    check('"n.txt"' in results[0] and "● search" in out, "it calls the tool, which is shown under its own name", results[0] + out)
    check("glob (string): Relative path filter" in results[1], "it explains one", results[1])
    check("no tool \"nope\"" in results[2] and "search" in results[2] and 'missing "query"' in results[3] and "secrets" in results[3],
          "mistakes are answered with what there is", str(results[2:]))
    tools = lambda b: [t["name"] for t in b["tools"]]
    check(tools(api.bodies[0]) == ["read_file", "write_file", "edit_file", "bash", "process", "more_tools"], "a small core", str(tools(api.bodies[0])))
    api, _, _ = run(["done"], "--no-save", "--no-undo", "-m", "openai/gpt-x")
    check(tools(api.bodies[0]) == ["read_file", "write_file", "apply_patch", "bash", "process", "exec", "more_tools"], "GPT gets the tools it knows",
          str(tools(api.bodies[0])))


if __name__ == "__main__":
    for test in (test_commands_together, test_order_is_kept, test_script, test_undo, test_interrupt, test_arguments, test_more_tools):
        with tempfile.TemporaryDirectory(prefix="ax_tool_layer_") as work, ExitStack() as servers:
            fixture.work = os.path.realpath(work)
            fixture.ws = str(pathlib.Path(fixture.work, "ws"))
            fixture.servers = servers
            servers.callback(fixture.stop_left)
            pathlib.Path(fixture.ws).mkdir()
            test()
    print("all tool layer tests passed")

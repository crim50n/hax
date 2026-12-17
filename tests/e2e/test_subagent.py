#!/usr/bin/env python3
"""Delegation across the process boundary, including wake-up and follow-up prompts."""

import json
import os
import select

import harness


def test_parallel_children_wake_parent() -> None:
    home, work = harness.make_home()
    os.mkfifo(work / "first")
    os.mkfifo(work / "second")
    # Give each worker its own gate before starting the next. Both reopen the same
    # script for their second turn, skipping the initial tool call.
    os.mkfifo(work / "child")
    (work / "one").write_text('tool bash {"command":"cat first"}\nend-turn\n')
    (work / "two").write_text(
        'tool bash {"command":"cat second"}\nend-turn\ntext Child answer.\nend-turn\n'
    )
    term = harness.Terminal(
        """
        tool subagent {"prompt":"first","description":"One"}
        tool bash {"command":"cat one > child && mv two child"}
        tool subagent {"prompt":"second","description":"Two"}
        end-turn
        text Both started.
        end-turn
        text One finished.
        end-turn
        text Both finished.
        end-turn
        """,
        home=home,
        workdir=work,
        extra_env={"HAX_MOCK_SUBAGENT_SCRIPT": "child"},
        size=(95, 48),
    )
    term.wait_for("❯")
    term.type("start")
    term.send("Enter")
    term.wait_for("Both started.")
    term.wait_for("2 background tasks")
    term.type("/tasks")
    term.send("Enter")
    term.wait_for("subagent general: Two")
    term.wait_for("subagent general: One")
    term.type("/tasks open")
    term.send("Enter")
    term.wait_for("Enter send follow-up")
    term.send("Down", "Enter")
    term.wait_for("❯ /tasks send t2")
    term.type("more context")
    term.send("Enter")
    term.wait_for("sent to t2")
    term.write_fifo(work / "first", "first\n")
    term.wait_for("One finished.")
    term.wait_for("1 background task")
    screen = term.screen()
    harness.expect("subagent sessionID=t1 finished" in screen, screen)
    harness.expect("subagent sessionID=t2 finished" not in screen, screen)
    term.write_fifo(work / "second", "second\n")
    term.wait_for("Both finished.")
    screen = term.screen()
    harness.expect(screen.count("Child answer.") == 2, screen)
    harness.expect("subagent sessionID=t2 finished" in screen, screen)


def test_stop_worker() -> None:
    home, work = harness.make_home()
    os.mkfifo(work / "started")
    os.mkfifo(work / "held")
    (work / "child").write_text(
        'tool bash {"command":"sleep 30 > held & kill -STOP $PPID; cat started; wait"}\n'
        "end-turn\ntext Unexpected.\nend-turn\n"
    )
    term = harness.Terminal(
        """
        tool subagent {"prompt":"block"}
        end-turn
        text Started.
        end-turn
        text Stopped.
        end-turn
        """,
        home=home,
        workdir=work,
        extra_env={"HAX_MOCK_SUBAGENT_SCRIPT": "child"},
    )
    term.wait_for("❯")
    fd = os.open(work / "held", os.O_RDONLY | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as held:
        term.type("start")
        term.send("Enter")
        term.wait_for("Started.")
        term.write_fifo(work / "started", "ready\n")
        term.type("/tasks open")
        term.send("Enter")
        term.wait_for("Enter send follow-up")
        term.send("C-d")
        term.wait_for("stopped 1 task")
        term.wait_for("Stopped.")
        ready, _, _ = select.select([held], [], [], 2)
        harness.expect(bool(ready) and held.read() == b"", "nested command released its pipe")
    harness.expect("Unexpected." not in term.screen(), term.screen())


def test_history_cut_stops_tasks() -> None:
    for action in ("/undo 1", "/fork 1"):
        term = harness.Terminal(
            """
            tool subagent {"prompt":"block"}
            end-turn
            text Started.
            end-turn
            """,
            extra_env={"HAX_NO_SESSION": "0", "HAX_MOCK_SUBAGENT_SCRIPT": "blocked"},
        )
        os.mkfifo(term.workdir / "blocked")
        term.wait_for("❯")
        term.type("start")
        term.send("Enter")
        term.wait_for("Started.")
        term.type(action)
        term.send("Enter")
        term.wait_for(f"▌ {action}")
        term.wait_for("❯")
        term.type("/tasks")
        term.send("Enter")
        term.wait_for("no background tasks")
        term.type("/tasks send t1 more")
        term.send("Enter")
        term.wait_for("unknown subagent sessionID")


def test_no_session_applies_to_child() -> None:
    child = harness.scratch_dir() / "child"
    child.write_text("text No recording.\nend-turn\n")
    result = harness.run_oneshot(
        "start",
        """
        tool subagent {"prompt":"one"}
        tool task_wait {"id":"t1"}
        tool subagent {"sessionID":"t1","prompt":"two"}
        end-turn
        text Done.
        end-turn
        """,
        extra_args=["--json", "--no-session"],
        extra_env={"HAX_MOCK_SUBAGENT_SCRIPT": str(child), "HAX_NO_SESSION": "0"},
    )
    harness.expect("No recording." in result.stdout, "the child ran", result)
    harness.expect("session was not recorded" in result.stdout, "resume refused", result)


def test_follow_up_after_last_checkpoint() -> None:
    # Opening the first provider response proves the worker already read its steering input.
    # The next worker receives a different script and must resume the original session.
    home, work = harness.make_home()
    os.mkfifo(work / "child")
    (work / "first").write_text("text Initial response.\nend-turn\n")
    (work / "next").write_text("text Follow-up response.\nend-turn\n")
    proc = harness.spawn_hax(
        ["--json", "start"],
        """
        tool subagent {"prompt":"first"}
        tool bash {"command":"cat first > child && mv next child"}
        tool subagent {"sessionID":"t1","prompt":"second"}
        tool task_wait {"id":"t1"}
        end-turn
        text Done.
        end-turn
        """,
        home,
        work,
        extra_env={"HAX_MOCK_SUBAGENT_SCRIPT": "child", "HAX_NO_SESSION": "0"},
    )
    out, err = proc.communicate(timeout=10)
    result = harness.spawned_result(proc, out, err, work)
    harness.expect(out.count("Follow-up response.") == 1, "late steering delivered", result)
    harness.expect("Initial response." not in out, "no intermediate report", result)
    session_id = json.loads(out.splitlines()[0])["id"]
    logs = [p for p in home.rglob("*.jsonl") if session_id not in p.name]
    harness.expect(len(logs) == 1, "one child session", result)
    child = [json.loads(line) for line in logs[0].read_text().splitlines()]
    prompts = [item["text"] for item in child if item.get("kind") == "user"]
    harness.expect(prompts == ["first", "second"], str(prompts), result)


def test_steer_and_resume_recorded_child() -> None:
    home, work = harness.make_home()
    (work / "child").write_text(
        'tool write {"path":"forbidden","content":"unexpected"}\nend-turn\n'
        "text Read-only answer.\nend-turn\n"
    )
    proc = harness.spawn_hax(
        ["--json", "parent prompt"],
        """
        tool subagent {"agent":"explore","prompt":"first","model":"small"}
        tool subagent {"sessionID":"t1","prompt":"second"}
        end-turn
        tool task_wait {"id":"t1"}
        end-turn
        tool subagent {"sessionID":"t1","agent":null,"model":null,"prompt":"third"}
        end-turn
        text Answer.
        end-turn
        text Answer.
        end-turn
        """,
        home,
        work,
        extra_env={"HAX_MOCK_SUBAGENT_SCRIPT": "child", "HAX_NO_SESSION": "0"},
    )
    out, err = proc.communicate(timeout=10)
    result = harness.spawned_result(proc, out, err, work)
    records = [json.loads(line) for line in out.splitlines()]
    harness.expect(proc.returncode == 0, "parent exited normally", result)
    harness.expect(not (work / "forbidden").exists(), "explore cannot write", result)
    harness.expect(records[-1]["text"] == "Answer.", "parent completed", result)
    harness.expect(
        out.rfind("Read-only answer.") < out.rfind('"kind":"assistant"'),
        "the final answer follows the last report",
        result,
    )
    harness.expect(out.count("Read-only answer.") == 2, "one answer per run", result)
    logs = [p for p in home.rglob("*.jsonl") if records[0]["id"] not in p.name]
    harness.expect(len(logs) == 1, "one child session", result)
    child = [json.loads(line) for line in logs[0].read_text().splitlines()]
    harness.expect(child[0]["model"] == "small", "child model selected", result)
    prompts = [item["text"] for item in child if item.get("kind") == "user"]
    harness.expect(prompts == ["first", "second", "third"], str(prompts), result)
    resume = harness.spawn_hax(
        ["--json", f"--resume={child[0]['id']}", "again"], "text Wrong.\nend-turn\n", home, work
    )
    _, err = resume.communicate(timeout=10)
    harness.expect(resume.returncode != 0 and "no session matching" in err, err)


def test_follow_up_before_collection() -> None:
    term = harness.Terminal(
        """
        tool subagent {"prompt":"first"}
        tool bash {"command":"cat gate"}
        end-turn
        text Received.
        end-turn
        """,
        extra_env={"HAX_MOCK_SUBAGENT_SCRIPT": "child", "HAX_NO_SESSION": "0"},
        size=(95, 44),
    )
    os.mkfifo(term.workdir / "gate")
    os.mkfifo(term.workdir / "child")
    term.wait_for("❯")
    term.type("start")
    term.send("Enter")
    term.wait_for("[bash] cat gate")
    term.send("Escape")
    term.wait_for("pausing...")
    term.write_fifo(term.workdir / "child", "text First report.\nend-turn\n")
    term.write_fifo(term.workdir / "gate", "ok\n")
    term.wait_for("paused — enter to continue")
    term.type("/tasks")
    term.send("Enter")
    term.wait_for("exit 0")
    (term.workdir / "child").unlink()
    (term.workdir / "child").write_text("text Second report.\nend-turn\n")
    term.type("/tasks send t1 second")
    term.send("Enter")
    term.wait_for("sent to t1")
    term.send("Enter")
    term.wait_for("Second report.")
    screen = term.screen()
    harness.expect(screen.count("First report.") == screen.count("Second report.") == 1, screen)


def test_disabled_and_unknown_child() -> None:
    for args, env, message in (
        ('"agent":"general"', {"HAX_NO_SUBAGENTS": "1"}, "disabled"),
        ('"agent":"general"', {"HAX_NO_TASKS": "1"}, "disabled"),
        ('"agent":"general"', {"HAX_SUBAGENT_DEPTH": "2"}, "depth limit"),
        ('"sessionID":"other"', {}, "unknown subagent sessionID"),
    ):
        result = harness.run_oneshot(
            "start",
            f'tool subagent {{"prompt":"test",{args}}}\nend-turn\ntext Done.\nend-turn\n',
            extra_args=["--json"],
            extra_env=env,
        )
        harness.expect(message in result.stdout, "recoverable delegation error", result)


harness.main(globals())

#!/usr/bin/env python3
"""Composing, steering and queuing prompts while the REPL is working."""

import os

import harness


def working() -> harness.Terminal:
    term = harness.Terminal(
        """
        tool bash {"command":"cat fifo"}
        end-turn
        text First answer.
        end-turn
        text Second answer.
        end-turn
        text Third answer.
        end-turn
        """,
        size=(90, 40),
    )
    os.mkfifo(term.workdir / "fifo")
    term.wait_for("❯")
    term.type("start")
    term.send("Enter")
    term.wait_for("[bash] cat fifo")
    return term


def test_steer_before_queue() -> None:
    term = working()
    term.type("later")
    term.send("C-x", "Enter")
    term.type("last")
    term.send("C-x", "Enter")
    term.type("café 中!")
    term.send("BSpace", "Enter")
    term.wait_for("1 steering · 2 queued · later")
    term.type("unfinished")
    term.wait_for("❯ unfinished")
    term.write_fifo(term.workdir / "fifo", "ok\n")
    term.wait_for("Third answer.")
    term.wait_for("❯ unfinished")
    screen = term.screen()
    messages = [
        "▌ café 中",
        "First answer.",
        "▌ later",
        "Second answer.",
        "▌ last",
        "Third answer.",
        "❯ unfinished",
    ]
    positions = [screen.index(message) for message in messages]
    harness.expect(positions == sorted(positions), screen)
    harness.expect("queued" not in screen and "steering" not in screen, screen)


def test_manage_and_promote() -> None:
    term = working()
    for text in ("one", "two", "three"):
        term.type(text)
        term.send("C-x", "Enter")
    term.send("C-x", "q", "Down")
    term.wait_for("2/3 queued · two")
    term.send("C-d")
    term.wait_for("2/2 queued · three")
    term.send("C-u")
    term.wait_for("❯ three")
    term.send("C-x", "Enter", "Enter")
    term.wait_for("1 steering · 1 queued · three")
    term.send("C-x", "q", "Enter")
    term.wait_for("2 steering")
    term.write_fifo(term.workdir / "fifo", "ok\n")
    term.wait_for("First answer.")
    screen = term.screen()
    harness.expect(screen.index("▌ one") < screen.index("▌ three") < screen.index("First"), screen)
    harness.expect("two" not in screen, screen)


def test_pause_restores_unsent() -> None:
    term = working()
    term.type("later")
    term.send("C-x", "Enter", "C-x", "q", "Escape")
    term.wait_for("enter steer first")
    term.type("draft")
    term.send("Escape")
    term.wait_for("pausing...")
    term.write_fifo(term.workdir / "fifo", "ok\n")
    term.wait_for("1 unsent")
    term.wait_for("❯ draft")
    term.send("Up")
    term.wait_for("❯ later")
    harness.expect("First answer." not in term.screen(), "pause stops automatic delivery")


def test_paste_during_stream() -> None:
    term = harness.Terminal("text Streaming\ndelay 30000\ntext done\nend-turn\n")
    term.wait_for("❯")
    term.type("start")
    term.send("Enter")
    term.wait_for("Streaming")
    term.type("\x1b[200~first\r\nsecond\x1b[201~")
    term.wait_for("❯ first↵second")
    term.send("C-c")
    term.type("/new")
    term.send("Enter")
    term.wait_for("Slash commands need an idle prompt")
    term.send("Escape", "Escape")
    term.wait_for("[interrupted]")
    term.wait_for("❯ /new")


harness.main(globals())

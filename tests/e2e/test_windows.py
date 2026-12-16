#!/usr/bin/env python3
"""Exercise the standalone binary on Windows, where the tmux harness cannot run."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> None:
    exe = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="hax windows ") as folder:
        work = Path(folder)
        system = Path(os.environ["SystemRoot"])
        env = {
            "SystemRoot": str(system),
            "WINDIR": str(system),
            "ComSpec": str(system / "System32/cmd.exe"),
            "PATH": str(system / "System32"),
            "PATHEXT": ".COM;.EXE;.BAT;.CMD",
            "TEMP": folder,
            "TMP": folder,
            "USERPROFILE": folder,
            "HAX_PROVIDER": "mock",
            "HAX_NO_SESSION": "0",
            "HAX_MOCK_SCRIPT": "turns.txt",
            "HAX_CATALOG_URL": "",
            "HAX_POWERSHELL_BACKGROUND_YIELD": "1ms",
            "HAX_TRANSCRIPT": "transcript.txt",
        }

        def run(*args: str, timeout: int = 30) -> str:
            result = subprocess.run(
                [exe, *args],
                cwd=work,
                env=env,
                input=b"",
                stdout=subprocess.PIPE,
                timeout=timeout,
                check=True,
            )
            return result.stdout.decode("utf-8").strip()

        def acl(path: Path) -> str:
            # /save writes the name and SDDL on separate lines, independent of the console locale.
            saved = work / "acl.txt"
            subprocess.run(
                [system / "System32/icacls.exe", path, "/save", saved],
                stdout=subprocess.PIPE,
                check=True,
                timeout=15,
            )
            return saved.read_text(encoding="utf-16-le").splitlines()[1]

        print(run("--version"))
        script = work / "turns.txt"
        project = work / "café 中.txt"
        project.write_bytes(b"before")
        subprocess.run(
            [system / "System32/icacls.exe", project, "/inheritance:d"],
            check=True,
            stdout=subprocess.PIPE,
        )
        original_acl = acl(project)
        script.write_text(
            'tool write {"path":"sub dir\\\\file.txt","content":"first\\n"}\nend-turn\n'
            'tool edit {"path":"sub dir/file.txt","old_string":"first","new_string":"café 中"}\n'
            "end-turn\n"
            'tool powershell {"command":"$PSVersionTable.PSEdition; cmd.exe /d /c exit 17",'
            '"timeout_seconds":4294967296}\n'
            "end-turn\n"
            'tool powershell {"command":"Write-Output \'café 中\'",'
            '"background":true,"name":"child"}\n'
            "end-turn\n"
            'tool task_wait {"id":"child","timeout_seconds":4294967296}\nend-turn\n'
            'tool powershell {"command":"cmd.exe /d /c exit 17; '
            'Get-Item missing-file -ErrorAction Ignore"}\nend-turn\n'
            'tool powershell {"command":"Get-Item missing-file -ErrorAction SilentlyContinue; '
            'cmd.exe /d /c exit 23"}\nend-turn\n'
            'tool write {"path":"café 中.txt","content":"after"}\n'
            "end-turn\n"
            'tool powershell {"command":"cmd.exe /d /c exit 17; '
            "$n='Get-Item'; & $n missing-file -ErrorAction Ignore\"}\nend-turn\n"
            'tool powershell {"command":"Get-Item missing-file -ErrorAction SilentlyContinue; '
            "$n='cmd.exe'; & $n /d /c exit 23\"}\nend-turn\n"
            'tool read {"path":"café 中.txt","offset":4294967297}\nend-turn\n'
            'tool read {"path":"café 中.txt","limit":4294967297}\n'
            "end-turn\ntext finished\nend-turn\n",
            encoding="utf-8",
            newline="\n",
        )
        # This batch starts six PowerShell processes, including the runner's cold start.
        assert run("-p", "test", timeout=120) == "finished"
        transcript = (work / "transcript.txt").read_text(encoding="utf-8")
        assert "[powershell]" in transcript and "[bash]" not in transcript
        assert "`curl.exe`" in transcript
        assert (work / "sub dir/file.txt").read_bytes() == "café 中\n".encode()
        session = next(work.rglob("*.jsonl"))
        records = [json.loads(line) for line in session.read_text(encoding="utf-8").splitlines()]
        outputs = [record["output"] for record in records if record.get("kind") == "tool_result"]
        assert "Desktop" in outputs[2] and "[exit 17]" in outputs[2], outputs
        assert "detached as task child" in outputs[3], outputs
        assert "café 中" in outputs[4] and "exit 0" in outputs[4], outputs
        assert "[exit 1]" in outputs[5] and "[exit 23]" in outputs[6], outputs
        assert "[exit 1]" in outputs[8] and "[exit 23]" in outputs[9], outputs
        assert "'offset' must be <=" in outputs[10] and "'limit' must be <=" in outputs[11], outputs
        assert project.read_bytes() == b"after", outputs
        assert acl(project) == original_acl
        private_acl = acl(session)
        assert private_acl.startswith("D:P") and private_acl.count("(") == 1, private_acl
        for directory in (session.parent, session.parent.parent):
            permissions = acl(directory)
            assert permissions.startswith("D:P") and permissions.count("(") == 1, permissions
        script.write_bytes(b"text resumed\nend-turn\n")
        assert run("-c", "-p", "again") == "resumed"
        assert acl(session) == private_acl

        link = work / "sub dir/alias"
        try:
            link.symlink_to("../second")
        except OSError as error:
            if getattr(error, "winerror", None) != 1314:  # Requires the symlink privilege.
                raise
        else:
            target = work / "new dir/café 中.txt"
            second = work / "second"
            second.symlink_to(target)
            script.write_bytes(
                b'tool write {"path":"sub dir/alias","content":"linked"}\nend-turn\n'
                b"text done\nend-turn\n"
            )
            run("-p", "write")
            assert link.is_symlink() and second.is_symlink() and target.read_bytes() == b"linked"
            second.unlink()
            second.symlink_to(link)
            run("-p", "cycle")
            assert link.is_symlink() and second.is_symlink()
            second.unlink()

        # A prompt can exceed the mock script's line limit and the encoded command-line limit.
        del env["HAX_MOCK_SCRIPT"]
        command = "$s='" + "x" * 16000 + "'; [IO.File]::WriteAllText('length.txt', $s.Length)"
        run("-p", f"run `{command}`")
        assert (work / "length.txt").read_bytes() == b"16000"
        assert not list(work.rglob("powershell-*.tmp"))
        # A foreground shell's descendants must be gone even if they kept stdout open.
        run(
            "-p",
            "run `$p=Start-Process -FilePath ($PSHOME + '\\powershell.exe') "
            "-ArgumentList '-NoProfile -Command Start-Sleep 60' -PassThru -NoNewWindow; "
            "[IO.File]::WriteAllText('child.pid', $p.Id)`",
        )
        child = int((work / "child.pid").read_text())
        subprocess.run(
            [
                system / "System32/WindowsPowerShell/v1.0/powershell.exe",
                "-NoProfile",
                "-NonInteractive",
                "-Command",
                f"if (Get-Process -Id {child} -ErrorAction Ignore) {{ exit 1 }}",
            ],
            cwd=work,
            env=env,
            stdin=subprocess.DEVNULL,
            check=True,
            timeout=15,
        )
        pwsh = shutil.which("pwsh")
        if pwsh:
            env["HAX_POWERSHELL_PATH"] = pwsh
            run("-p", "run `[IO.File]::WriteAllText('edition.txt', $PSVersionTable.PSEdition)`")
            assert (work / "edition.txt").read_bytes() == b"Core"


if __name__ == "__main__":
    main()

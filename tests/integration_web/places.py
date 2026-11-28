import itertools
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

from integration_support import (
    Server,
    assert_true,
    budget,
    event,
    live_process_states,
    tool_call,
    wait_until,
    write_mcp_server,
    write_session,
)
from web_support import web_host


def test_web_mcp_overview_toggles_and_restarts(root, home, *, binary):
    project = root / "mcp-overview"
    project.mkdir()
    fake = project / "fake_mcp.py"
    write_mcp_server(
        fake,
        "    if method == 'server/discover':\n"
        "        result = {'supportedVersions': ['2026-07-28'], 'capabilities': {'tools': {}}}\n"
        "    elif method == 'tools/list':\n"
        "        result = {'tools': [{'name': 'echo', 'inputSchema': {'type': 'object'}}]}\n"
        "    else:\n"
        "        result = {}\n",
    )
    server = {"command": sys.executable, "args": [str(fake)]}
    (project / ".mcp.json").write_text(
        json.dumps(
            {
                "mcpServers": {
                    "probe": server,
                    "broken": {"command": str(project / "missing"), "required": False},
                }
            }
        )
    )
    global_config = home / ".mcp.json"
    global_config.write_text(json.dumps({"mcpServers": {"probe": server, "extra": server}}))

    def status(value):
        return {row["name"]: row for row in value["state"]["mcp"]}

    try:
        with Server([lambda _, _body: event({"content": "unused"})]) as provider:
            with web_host(binary, root, home, provider.url) as (client, code, _, _):
                client.pair(code)
                session = client.create(project)
                value = client.until(session, lambda value: bool(value.get("pending")))
                client.command("reply", session, interaction_id=value["pending"]["id"], text="y")
                value = client.until(
                    session,
                    lambda value: (
                        value["metadata"]["status"] == "idle" and "mcp" in value.get("state", {})
                    ),
                )
                rows = status(value)
                assert_true(rows["probe"]["state"] == "ready", rows)
                assert_true(rows["probe"]["scope"] == "project", rows)
                assert_true(rows["probe"]["overrides"] and rows["probe"]["tools"] == 1, rows)
                assert_true(rows["extra"]["scope"] == "global", rows)
                assert_true(rows["broken"]["state"] == "failed", rows)
                assert_true(rows["broken"]["error"], rows)

                # Disabling edits the project file, stops the server now and
                # keeps the workspace trusted.
                result = client.command(
                    "tools", session, operation="mcp_enable", name="probe", enabled=False
                )
                rows = {row["name"]: row for row in result["result"]["mcp"]}
                assert_true(rows["probe"]["state"] == "disabled", rows)
                assert_true(rows["probe"]["tools"] == 0, rows)
                saved = json.loads((project / ".mcp.json").read_text())
                assert_true(saved["mcpServers"]["probe"]["disabled"] is True, saved)
                again = client.create(project)
                value = client.snapshot(again)
                assert_true(not value.get("pending"), value)

                result = client.command(
                    "tools", session, operation="mcp_enable", name="probe", enabled=True
                )
                rows = {row["name"]: row for row in result["result"]["mcp"]}
                assert_true(rows["probe"]["state"] == "ready", rows)
                assert_true(rows["probe"]["tools"] == 1, rows)
                saved = json.loads((project / ".mcp.json").read_text())
                assert_true("disabled" not in saved["mcpServers"]["probe"], saved)

                result = client.command("tools", session, operation="mcp_restart", name="broken")
                rows = {row["name"]: row for row in result["result"]["mcp"]}
                assert_true(rows["broken"]["state"] == "failed", rows)

                # A global server is switched in the user's own file.
                client.command(
                    "tools", session, operation="mcp_enable", name="extra", enabled=False
                )
                saved = json.loads(global_config.read_text())
                assert_true(saved["mcpServers"]["extra"]["disabled"] is True, saved)
                assert_true("disabled" not in saved["mcpServers"]["probe"], saved)
    finally:
        global_config.unlink(missing_ok=True)


def test_web_restarts_conversations_and_itself(root, home, *, binary):
    project = root / "restarts"
    project.mkdir()
    active = threading.Event()
    finish = threading.Event()
    held = threading.Event()

    def slow(_, _body):
        held.wait(budget(20))
        return event({"content": "Slow answer"})

    def through_restart(_, _body):
        active.set()
        finish.wait(budget(20))
        return event({"content": "Survived host restart"})

    with Server(
        [lambda _, _body: event({"content": "Remembered answer"}), slow, through_restart]
    ) as provider:
        with web_host(binary, root, home, provider.url) as (client, code, process, _):
            client.pair(code)
            session = client.create(project)
            client.command("submit", session, text="Remember this")
            value = client.until(
                session,
                lambda value: (
                    value["metadata"]["status"] == "idle"
                    and "Remembered answer" in json.dumps(value)
                ),
            )
            generation = value["metadata"]["generation"]

            # An idle conversation gets a fresh runtime that keeps its history.
            result = client.command("restart_conversations")["result"]
            assert_true(result == {"restarting": 1, "deferred": 0}, result)
            value = client.until(
                session,
                lambda value: (
                    value["metadata"].get("generation") not in ("", generation)
                    and value["metadata"]["status"] == "idle"
                ),
            )
            assert_true("Remembered answer" in json.dumps(value), value)
            other = client.command("restart_conversations", cwd=str(root / "elsewhere"))
            assert_true(other["result"] == {"restarting": 0, "deferred": 0}, other)
            # One conversation by id (the web's Restart): another id leaves it.
            other = client.command("restart_conversations", target_id="no-such-session")
            assert_true(other["result"] == {"restarting": 0, "deferred": 0}, other)
            generation = value["metadata"]["generation"]
            one = client.command("restart_conversations", target_id=session["id"])
            assert_true(one["result"] == {"restarting": 1, "deferred": 0}, one)
            value = client.until(
                session,
                lambda value: (
                    value["metadata"].get("generation") not in ("", generation)
                    and value["metadata"]["status"] == "idle"
                ),
            )

            # A busy conversation finishes its turn first, then restarts.
            generation = value["metadata"]["generation"]
            session = value["metadata"]
            client.command("submit", session, text="Take your time")
            client.until(session, lambda value: value["metadata"]["turn_active"])
            result = client.command("restart_conversations")["result"]
            held.set()
            assert_true(result == {"restarting": 0, "deferred": 1}, result)
            value = client.until(
                session,
                lambda value: (
                    value["metadata"].get("generation") not in ("", generation)
                    and value["metadata"]["status"] == "idle"
                ),
            )
            assert_true("Slow answer" in json.dumps(value), value)

            # The host re-execs in place: same process, new epoch, same pairing.
            session = value["metadata"]
            generation = value["metadata"]["generation"]
            client.command("submit", session, text="Continue through the host restart")
            assert_true(active.wait(budget(10)), "turn did not start")
            discovery = home / ".uagent/web/discovery.json"
            epoch = json.loads(discovery.read_text())["epoch"]
            grant = discovery.parent / "worker-previews" / session["id"]
            old_grant = grant.read_text()
            client.command("restart_host")

            def restarted():
                try:
                    current = json.loads(discovery.read_text())["epoch"]
                    # A detached worker gets a fresh URL before any client reopens it.
                    return (
                        current != epoch
                        and grant.read_text() != old_grant
                        and client.json("/api/sessions")[0] == 200
                    )
                except (OSError, ValueError, ConnectionError):
                    return False

            wait_until(restarted, "web host did not come back", timeout=20)
            assert_true(process.poll() is None, "host exited instead of re-exec")
            try:
                client.until(
                    session,
                    lambda value: (
                        value["metadata"].get("generation") == generation
                        and value["metadata"]["turn_active"]
                    ),
                )
            finally:
                finish.set()
            value = client.until(session, lambda value: not value["metadata"]["turn_active"])
            assert_true("Survived host restart" in json.dumps(value), value)


def test_web_conversation_starts_in_a_space_by_name(root, home, *, binary):
    """A name instead of a directory: the host keeps a folder for it under
    ~/.uagent/spaces, and the same name is the same folder."""
    with Server([event({"content": "ok"})]) as provider:
        with web_host(binary, root, home, provider.url) as (web, code, _, _env):
            web.pair(code)
            first = web.command("create", space="notes-1")["session"]
            again = web.command("create", space="Notes-1")["session"]
            space = (home / ".uagent" / "spaces" / "notes-1").resolve()
            assert_true(space.is_dir(), "the workspace was not created")
            assert_true(first["cwd"] == again["cwd"] == str(space), (first, again))
            assert_true(first["id"] != again["id"], "a second conversation was not started")
            for number, name in enumerate(("../outside", "a/b", "x" * 65)):
                status, refused, _ = web.json(
                    "/api/command",
                    {
                        "v": 2,
                        "kind": "create",
                        "request_id": f"{0xE0 + number:032x}",
                        "space": name,
                    },
                )
                assert_true(
                    status == 409 and "workspace's name" in refused["error"], (name, refused)
                )
            assert_true(not (home / ".uagent" / "outside").exists(), "a name left its folder")


def test_web_space_is_renamed_and_deleted(root, home, *, binary):
    """Renaming a space changes its name and nothing else; deleting it removes
    its conversations and its folder, never a folder that is no workspace."""
    with Server([event({"content": "ok"})]) as provider:
        with web_host(binary, root, home, provider.url) as (web, code, _, _env):
            web.pair(code)
            session = web.command("create", space="Trip to Rome")["session"]
            space = pathlib.Path(session["cwd"])
            assert_true(space.parent == (home / ".uagent" / "spaces").resolve(), space)
            other = web.command("create", space="other")["session"]

            def spaces():
                return {s["name"]: s["path"] for s in web.json("/api/sessions")[1]["spaces"]}

            assert_true(spaces() == {"other": other["cwd"], "Trip to Rome": str(space)}, spaces())

            renamed = web.command("space", action="rename", cwd=str(space), name="Rome 2027")
            assert_true(
                [s["name"] for s in renamed["result"]["spaces"]] == ["other", "Rome 2027"], renamed
            )
            same = web.command("create", space="rome 2027")["session"]
            assert_true(same["cwd"] == str(space), "the renamed space is another folder")
            listed = {s["id"]: s["cwd"] for s in web.json("/api/sessions")[1]["sessions"]}
            assert_true(listed.get(session["id"]) == str(space), "a conversation changed")
            for number, fields in enumerate(
                (
                    {"action": "rename", "cwd": str(space), "name": "other"},
                    {"action": "rename", "cwd": str(space), "name": "a/b"},
                    {"action": "rename", "cwd": str(root), "name": "mine"},
                    {"action": "delete", "cwd": str(root)},
                    {"action": "delete", "cwd": str(space.parent)},
                )
            ):
                status, refused, _ = web.json(
                    "/api/command",
                    {"v": 2, "kind": "space", "request_id": f"{0xF0 + number:032x}", **fields},
                )
                assert_true(status == 409, (fields, refused))
            assert_true(root.is_dir() and space.is_dir(), "a refused command removed a folder")

            # One of its conversations is running: it is closed first.
            (space / "notes.txt").write_text("keep?")
            running = web.command("activate", session)["session"]
            web.command("submit", running, text="hello")
            web.until(running, lambda value: value["metadata"]["status"] == "idle")
            elsewhere = root / "elsewhere"
            elsewhere.mkdir()
            agent = write_session(
                home,
                "agent-0123456789abcdef",
                [{"role": "system", "content": "s"}],
                cwd=elsewhere,
                agent={"parent": running["id"], "edits": "folder", "depth": 1},
            )
            assert_true(running.get("presence") == "active", running)
            deleted = web.command("space", action="delete", cwd=str(space))
            assert_true([s["name"] for s in deleted["result"]["spaces"]] == ["other"], deleted)
            assert_true(not space.exists(), "the workspace's folder is still there")
            left = [s["cwd"] for s in web.json("/api/sessions")[1]["sessions"]]
            assert_true(left == [other["cwd"]], left)
            assert_true(not agent.exists(), "its agent working elsewhere is left")


def test_idle_session_stops_and_a_message_starts_it_again(root, home, *, binary):
    from session_support import runtime_directory

    project = root / "idle-session"
    project.mkdir()
    with Server([event({"content": "first-ok"}), event({"content": "second-ok"})]) as provider:
        with web_host(
            binary, root, home, provider.url, extra_env={"UAGENT_INTERNAL_IDLE_S": "2"}
        ) as (web, code, _, _env):
            web.pair(code)
            session = web.create(project)
            web.command("permissions", session, mode="yolo")
            web.command("submit", session, text="one")
            web.until(session, lambda value: "first-ok" in json.dumps(value))

            def sockets():
                return list(runtime_directory(home).glob("*.sock"))

            wait_until(lambda: not sockets(), "idle session kept running", timeout=30)
            saved = web.until(session, lambda value: value["metadata"]["status"] == "saved")
            assert_true("first-ok" in json.dumps(saved), saved)
            # No resume step: a command for the runtime starts it, a setting
            # as much as a message.
            web.command("model", saved["metadata"], operation="catalog")
            started = web.until(session, lambda value: value["metadata"]["generation"])
            web.command("submit", started["metadata"], text="two")
            again = web.until(session, lambda value: "second-ok" in json.dumps(value))
            # The same session: its settings came back with it.
            assert_true(again["state"]["permissions"]["mode"] == "yolo", again["state"])


def test_web_interrupt_stops_a_command_that_ignores_being_asked(root, home, *, binary):
    """Stop asks a running command to end, then ends it: the turn does not
    wait out a command that ignores the request."""
    project = root / "interrupt-project"
    project.mkdir()
    started = project / "started"
    command = f"trap '' TERM; echo $$ > {started}; sleep 30 & wait"
    with Server(
        [tool_call("run", {"command": command, "yield_ms": 0}), event({"content": "after"})]
    ) as provider:
        with web_host(binary, root, home, provider.url) as (client, code, _, _):
            client.pair(code)
            session = client.create(project)
            client.command("permissions", session, mode="yolo")
            client.command("submit", session, text="go")
            # The shell creates the file before it writes its pid.
            wait_until(
                lambda: started.exists() and started.read_text().strip(),
                "the command never started",
                timeout=10,
            )
            shell = int(started.read_text())
            asked = time.monotonic()
            client.command("interrupt", client.snapshot(session)["metadata"])
            client.until(session, lambda value: not value["metadata"]["turn_active"])
            assert_true(time.monotonic() - asked < budget(8), "the interrupt waited on the command")
            assert_true(not live_process_states([shell]), "the command outlived its interrupt")


def test_stopped_session_starts_for_several_commands_and_says_why_it_cannot(root, home, *, binary):
    project = root / "restart-project"
    project.mkdir()
    with Server([event({"content": "unused"})]) as provider:
        with web_host(binary, root, home, provider.url) as (web, code, _, _env):
            web.pair(code)
            session = web.create(project)

            def stop():
                live = web.until(session, lambda value: value["metadata"]["generation"])
                web.command("close", live["metadata"])
                return web.until(session, lambda value: value["metadata"]["status"] == "saved")

            def send(request, kind, **values):
                return web.json(
                    "/api/command",
                    {
                        "v": 2,
                        "kind": kind,
                        "request_id": request * 32,
                        "session_id": session["id"],
                        "generation": "",
                        **values,
                    },
                )

            stop()
            # A settings screen opens with several commands at once: each
            # waits for the one start instead of being refused during it.
            outcomes = []
            threads = [
                threading.Thread(target=lambda r=r, k=k, v=v: outcomes.append(send(r, k, **v)))
                for r, k, v in (
                    ("a", "model", {"operation": "catalog"}),
                    ("b", "tools", {"operation": "catalog"}),
                    ("c", "permissions", {}),
                )
            ]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
            assert_true(
                all(status == 200 and body.get("accepted") for status, body, _ in outcomes),
                [body for _, body, _ in outcomes],
            )

            stop()
            # A conversation whose folder is gone cannot run: it says so at
            # once, not after a wait for a runtime that already ended.
            shutil.rmtree(project)
            started = time.monotonic()
            status, body, _ = send("d", "model", operation="catalog")
            assert_true(
                status == 409
                and "folder no longer exists" in body.get("error", "")
                and time.monotonic() - started < 2,
                (status, body, time.monotonic() - started),
            )


def test_folder_overview_counts_spend_changes_and_git(root, home, *, binary):
    project = root / "overview"
    project.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "main", str(project)], check=True)
    (project / "loose.txt").write_text("not committed\n")
    answers = [
        tool_call("write_file", {"path": "notes.md", "content": "one\ntwo\n"}),
        tool_call(
            "todo",
            {
                "items": [
                    {"text": "Write notes", "status": "done"},
                    {"text": "Read them", "status": "pending"},
                ]
            },
        ),
        event({"content": "written"}),
    ]
    with Server(answers) as provider:
        with web_host(binary, root, home, provider.url) as (web, code, _, _env):
            web.pair(code)
            session = web.command("activate", web.command("create", cwd=str(project))["session"])
            session = session["session"]
            web.until(session, lambda value: value["metadata"]["status"] == "idle")
            web.command("submit", session, text="/yolo")
            web.command("submit", session, text="write notes")
            web.until(
                session,
                lambda value: (
                    value["metadata"]["status"] == "idle"
                    and "written" in json.dumps(value["state"]["view"])
                ),
            )
            path = urllib.parse.quote(str(project.resolve()))
            status, facts, _ = web.json(f"/api/folder?path={path}")
            assert_true(status == 200, facts)
            assert_true(facts["changed"] == {"files": 1, "added": 2, "removed": 0}, facts)
            assert_true(facts["git"]["branch"] == "main", facts)
            # The note, and the file the turn wrote.
            assert_true(facts["git"]["uncommitted"] == 2, facts)
            assert_true(set(facts["spend"]) == {"today", "week"}, facts)
            missing = web.json("/api/folder?path=/no/such/folder")[0]
            assert_true(missing == 404, missing)
            # The list names each conversation's to-do progress and spend.
            listed = next(
                item
                for item in web.json("/api/sessions?refresh=1")[1]["sessions"]
                if item["id"] == session["id"]
            )
            assert_true(listed["todo"] == {"done": 1, "total": 2, "current": "Read them"}, listed)
            assert_true(isinstance(listed["cost"], (int, float)), listed)


def test_web_about_says_which_chrome_a_container_holds_and_looks_again(root, home, *, binary):
    # What the container's updater leaves on the data volume, and an updater
    # standing in for it that finds a newer Chrome. The browser's folder has
    # to be private and short enough for its sockets.
    # Resolved: on macOS /tmp is a link, which a private folder may not pass.
    data = pathlib.Path(tempfile.mkdtemp(prefix="ub-", dir="/tmp")).resolve()
    try:
        (data / "chrome").mkdir()
        status = data / "chrome/status"
        status.write_text("ready 157.0.1-1\n")
        tools = root / "tools"
        tools.mkdir()
        updater = tools / "chrome-update"
        updater.write_text(f"#!/bin/sh\nsleep 0.3\necho 'ready 158.0.2-1' >'{status}'\n")
        updater.chmod(0o755)
        env = {"UAGENT_BROWSER_DATA": str(data), "PATH": f"{tools}:{os.environ['PATH']}"}
        with Server([lambda _, _body: event({"content": "unused"})]) as provider:
            with web_host(binary, root, home, provider.url, extra_env=env) as (client, code, _, _):
                client.pair(code)
                shown = client.command("update")["result"]["chrome"]
                assert_true(shown["status"] == "ready 157.0.1-1" and not shown["checking"], shown)
                assert_true(shown["checked_ms"] > 0, shown)
                client.command("update", action="chrome")

                def found():
                    chrome = client.command("update")["result"]["chrome"]
                    return (chrome["status"], chrome["checking"]) == ("ready 158.0.2-1", False)

                wait_until(found, "the updater's finding did not show")
    finally:
        shutil.rmtree(data, ignore_errors=True)


def test_web_update_is_checked_installed_and_restarts_the_host(root, home, *, binary):
    # An install as its installer leaves it, and a folder standing in for
    # GitHub: the newest release and its installer.
    prefix = root / "prefix"
    (prefix / "bin").mkdir(parents=True)
    (prefix / "share/uagent").mkdir(parents=True)
    installed = prefix / "bin/uagent"
    shutil.copy2(binary, installed)
    (prefix / "share/uagent/install").write_text("release\n")
    releases = root / "releases"
    releases.mkdir()
    page = "https://github.com/timongentzsch/uAgent/releases/tag/v999.0.0"
    (releases / "latest.json").write_text(
        json.dumps({"tag_name": "v999.0.0", "body": "- faster", "html_url": page})
    )
    (releases / "install.sh").write_text(
        "#!/bin/sh\n"
        'echo "installing $UAGENT_VERSION"\n'
        '[ "$UAGENT_NONINTERACTIVE$UAGENT_INSTALL" = 1here ] || exit 3\n'
        '[ "$UAGENT_VERSION" != 999.0.0 ] || echo "$UAGENT_VERSION" >"$UAGENT_PREFIX/installed"\n'
    )
    stand_in = {"UAGENT_INTERNAL_RELEASES": str(releases)}
    with Server([lambda _, _body: event({"content": "unused"})]) as provider:
        with web_host(installed, root, home, provider.url, extra_env=stand_in) as (
            client,
            code,
            process,
            _,
        ):
            client.pair(code)
            shown = client.command("update")["result"]
            assert_true(
                (shown["install"], shown["available"], shown["apply"]) == ("release", False, False),
                shown,
            )
            status, refused = client.send("update", action="upgrade")
            assert_true(status == 409 and refused["error"] == "unknown update action", refused)
            checked = client.command("update", action="check")["result"]
            assert_true(
                (checked["latest"], checked["available"], checked["apply"], checked["blocked"])
                == ("999.0.0", True, True, ""),
                checked,
            )
            assert_true((checked["notes"], checked["url"]) == ("- faster", page), checked)
            assert_true("install.sh | sh" in checked["command"], checked)

            # Only the release GitHub named is installed.
            client.command("update", action="apply", version="998.0.0")
            wait_until(
                lambda: not client.command("update")["result"]["installing"],
                "the refusal did not arrive",
            )
            refused = client.command("update")["result"]
            assert_true("cannot be updated" in refused["error"], refused)
            assert_true(not (prefix / "installed").exists(), "installed another version")

            discovery = home / ".uagent/web/discovery.json"
            epoch = json.loads(discovery.read_text())["epoch"]
            client.command("update", action="apply", version="999.0.0")

            def restarted():
                try:
                    current = json.loads(discovery.read_text())["epoch"]
                    return current != epoch and client.json("/api/sessions")[0] == 200
                except (OSError, ValueError, ConnectionError):
                    return False

            wait_until(restarted, "the host did not restart after the update", timeout=20)
            assert_true(process.poll() is None, "host exited instead of re-exec")
            assert_true((prefix / "installed").read_text() == "999.0.0\n", "not installed")


def test_web_unfiled_conversation_is_offered_where_it_belongs(root, home, *, binary):
    """A first message in Scratch goes to the title's model with the earlier
    conversations; what fits comes back as the suggestion, and `keep` answers
    it with "here"."""

    def route(_, body):
        text = json.dumps(body["messages"])
        if "Title this coding session" not in text:
            return event({"content": "Recorded answer"})
        if "<conversations>" not in text:
            return event({"content": "Fix the pairing test"})
        assert_true("1. Fix the pairing test" in text, text)
        return event({"content": "Pairing test again\nfits: 1 continues"})

    with Server([route]) as provider:
        env = {"UAGENT_TITLE_MODEL": ""}
        with web_host(binary, root, home, provider.url, extra_env=env) as (web, code, _, _):
            web.pair(code)
            earlier = web.create(root)
            web.command("submit", earlier, text="the pairing test fails one run in five")
            web.until(earlier, lambda value: value["metadata"]["title"] == "Fix the pairing test")
            filed = web.until(earlier, lambda value: value["metadata"]["status"] == "idle")
            assert_true(not filed["metadata"].get("suggestion"), filed["metadata"])

            unfiled = web.command("create", space="Scratch")["session"]
            unfiled = web.command("activate", unfiled)["session"]
            web.command("submit", unfiled, text="the pairing test is flaky again")
            # The suggestion is told at the step that took it, the title with
            # the turn's next checkpoint.
            value = web.until(
                unfiled,
                lambda value: (
                    value["metadata"].get("suggestion")
                    and value["metadata"]["title"] == "Pairing test again"
                ),
            )
            assert_true(
                value["metadata"]["suggestion"]["options"]
                == [{"cwd": filed["metadata"]["cwd"], "session": earlier["id"]}],
                value["metadata"]["suggestion"],
            )
            web.until(unfiled, lambda value: value["metadata"]["status"] == "idle")
            web.command("keep", unfiled)
            web.until(unfiled, lambda value: value["metadata"]["suggestion"] == {"dismissed": True})
            # A suggested new workspace is created by the move that names it,
            # and what moved carries no suggestion with it.
            moved = web.command("move", unfiled, space="Lisbon trip")["result"]
            assert_true("/spaces/" in moved["cwd"] and moved["id"] == unfiled["id"], moved)
            assert_true(not moved.get("suggestion"), moved)


def test_web_suggestion_arrives_while_the_first_turn_works(root, home, *, binary):
    """The title's reply is taken between steps, and the place it names
    reaches clients then, not when the turn ends: the turn here keeps taking
    steps until the suggestion has been seen."""
    seen = threading.Event()
    looks = itertools.count()

    def route(_, body):
        text = json.dumps(body["messages"])
        if "Title this coding session" in text:
            listed = "<conversations>" in text
            return event({"content": "Named" + ("\nfits: 1" if listed else "")})
        if "Decide where a conversation belongs" in text:
            return event({"content": "none"})
        if "second question" not in text:
            return event({"content": "Recorded answer"})
        look = next(looks)
        if seen.is_set() or look >= 200:
            return event({"content": "Looked"})
        time.sleep(0.05)
        # A different path each time: the same call over and over ends a turn.
        return tool_call("read_path", {"path": "/".join(["."] * (look % 5 + 1))})

    with Server([route]) as provider:
        env = {"UAGENT_TITLE_MODEL": ""}
        with web_host(binary, root, home, provider.url, extra_env=env) as (web, code, _, _):
            web.pair(code)
            earlier = web.create(root)
            web.command("submit", earlier, text="first question")
            web.until(earlier, lambda value: value["metadata"]["title"] == "Named")
            filed = web.until(earlier, lambda value: value["metadata"]["status"] == "idle")
            unfiled = web.command("create", space="Scratch")["session"]
            unfiled = web.command("activate", unfiled)["session"]
            web.command("submit", unfiled, text="second question")
            try:
                value = web.until(unfiled, lambda value: value["metadata"].get("suggestion"))
                # The file was last saved before the reply came: reading the
                # list again must not put what it says over what is known.
                web.json("/api/sessions?refresh=1")
                reread = web.snapshot(unfiled)["metadata"]
            finally:
                seen.set()
            assert_true(value["metadata"]["turn_active"], value["metadata"])
            assert_true(
                reread["turn_active"] and reread["suggestion"] == value["metadata"]["suggestion"],
                reread,
            )
            assert_true(
                value["metadata"]["suggestion"]["options"] == [{"cwd": filed["metadata"]["cwd"]}],
                value["metadata"]["suggestion"],
            )
            web.until(unfiled, lambda value: value["metadata"]["status"] == "idle")


def test_web_suggestion_shows_while_a_call_waits_for_approval(root, home, *, binary):
    """A turn that stops to ask for approval may stay stopped for long. The
    place its first message fits is told by then, not after the answer."""
    titled = threading.Event()

    def route(_, body):
        text = json.dumps(body["messages"])
        if "Title this coding session" in text:
            listed = "<conversations>" in text
            titled.set()
            return event({"content": "Named" + ("\nfits: 1" if listed else "")})
        if "Decide where a conversation belongs" in text:
            return event({"content": "none"})
        if "second question" not in text:
            return event({"content": "Recorded answer"})
        if '"role": "tool"' in text:
            return event({"content": "Ran it"})
        # The title's reply has gone out; the agent needs a moment to hold it
        # before this reply's call asks for approval.
        titled.wait(budget(10))
        time.sleep(budget(0.5))
        return tool_call("run", {"command": "true"})

    with Server([route]) as provider:
        env = {"UAGENT_TITLE_MODEL": ""}
        with web_host(binary, root, home, provider.url, extra_env=env) as (web, code, _, _):
            web.pair(code)
            earlier = web.create(root)
            web.command("submit", earlier, text="first question")
            filed = web.until(earlier, lambda value: value["metadata"]["status"] == "idle")
            titled.clear()
            unfiled = web.command("create", space="Scratch")["session"]
            unfiled = web.command("activate", unfiled)["session"]
            web.command("submit", unfiled, text="second question")
            waiting = web.until(unfiled, lambda value: bool(value.get("pending")))
            assert_true(
                (waiting["metadata"].get("suggestion") or {}).get("options")
                == [{"cwd": filed["metadata"]["cwd"]}],
                waiting["metadata"],
            )
            web.command("reply", unfiled, interaction_id=waiting["pending"]["id"], text="y")
            web.until(unfiled, lambda value: value["metadata"]["status"] == "idle")


def test_the_context_parts_count_a_real_mcp_servers_tools(root, home, *, binary):
    project = root / "mcp-context"
    project.mkdir()
    fake = project / "fake_mcp.py"
    write_mcp_server(
        fake,
        "    if method == 'server/discover':\n"
        "        result = {'supportedVersions': ['2026-07-28'], 'capabilities': {'tools': {}}}\n"
        "    elif method == 'tools/list':\n"
        "        result = {'tools': [\n"
        "            {'name': 'echo', 'description': 'Echoes', 'inputSchema': {'type': 'object'}},\n"
        "            {'name': 'add', 'description': 'Adds two numbers', 'inputSchema':\n"
        "             {'type': 'object', 'properties': {'a': {'type': 'number'}}}}]}\n"
        "    else:\n"
        "        result = {}\n",
    )
    (project / ".mcp.json").write_text(
        json.dumps(
            {
                "mcpServers": {
                    "probe": {"command": sys.executable, "args": [str(fake)]},
                    "broken": {"command": str(project / "missing"), "required": False},
                }
            }
        )
    )
    with Server([lambda _, _body: event({"content": "fine"})]) as provider:
        with web_host(binary, root, home, provider.url) as (client, code, _, _):
            client.pair(code)
            session = client.create(project)
            value = client.until(session, lambda value: bool(value.get("pending")))
            client.command("reply", session, interaction_id=value["pending"]["id"], text="y")
            value = client.until(
                session,
                lambda value: value["metadata"]["status"] == "idle" and "mcp" in value["state"],
            )
            parts = value["state"]["context_parts"]
            catalogue = client.command("tools", session, operation="catalog")["result"]
            mcp = [tool for tool in catalogue["tools"] if tool["provider"] == "mcp:probe"]
            builtin = [tool for tool in catalogue["tools"] if tool["category"] != "mcp"]
            assert_true(
                sorted(tool["name"] for tool in mcp) == ["probe_add", "probe_echo"]
                and parts["tools"]["mcp"]["count"] == 2
                and parts["parts"]["mcp"] == parts["tools"]["mcp"]["bytes"] > 0
                and parts["tools"]["tools"]["count"] == sum(tool["active"] for tool in builtin),
                (parts, catalogue),
            )

            # A tool switched off is counted as not offered.
            hidden = parts["tools"]["hidden"]["count"]
            client.command("tools", session, operation="set", name="probe_echo", active=False)
            parts = client.until(
                session,
                lambda value: value["state"]["context_parts"]["tools"]["mcp"]["count"] == 1,
            )["state"]["context_parts"]
            assert_true(parts["tools"]["hidden"]["count"] == hidden + 1, parts)

            # A server that died is not offered at the next turn, nor counted.
            subprocess.run(["pkill", "-f", str(fake)], check=False)
            client.command("submit", session, text="hello")
            value = client.until(
                session,
                lambda value: value["metadata"]["status"] == "idle" and value["state"]["turns"],
            )
            sent = [tool["function"]["name"] for tool in provider.requests[-1][1]["tools"]]
            parts = value["state"]["context_parts"]
            catalogue = client.command("tools", session, operation="catalog")["result"]
            assert_true(
                not any(name.startswith("probe_") for name in sent)
                and "mcp" not in parts["tools"]
                and parts["parts"]["mcp"] == 0
                and not any(tool["provider"] == "mcp:probe" for tool in catalogue["tools"]),
                (sent, parts),
            )

import base64
import hashlib
import json
import os
import shlex
import subprocess
import threading
import time

from integration_sandbox import require_sandbox
from integration_support import (
    OPENROUTER_SUPPORTS,
    SMALL_PNG,
    Server,
    assert_true,
    base_env,
    budget,
    config_skill_env,
    event,
    function_names,
    open_config_skill,
    provider_env,
    run,
    run_dialog,
    run_pty,
    save_settings,
    saved_settings,
    test_providers,
    tool_call,
    tool_results,
    two_route_providers,
    uagent_show,
    write_json_response,
    write_sse_sequence,
)


def test_streamed_search_citations(root, home, *, binary):
    citation = {
        "type": "url_citation",
        "url_citation": {
            "url": "https://example.com/source",
            "title": "Source",
            "content": "search snippet",
        },
    }
    citation_without_usage = {
        "type": "url_citation",
        "url_citation": {
            "url": "https://example.com/legacy",
            "title": "Legacy source",
            "content": "legacy snippet",
        },
    }
    with Server(
        [
            {
                "choices": [
                    {
                        "delta": {"content": "grounded", "annotations": [citation]},
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 2,
                    "completion_tokens": 1,
                    "server_tool_use_details": {"web_search_requests": 1},
                },
            },
            {
                "choices": [
                    {
                        "delta": {
                            "content": "legacy",
                            "annotations": [citation_without_usage],
                        },
                        "finish_reason": "stop",
                    }
                ],
                "usage": {"prompt_tokens": 2, "completion_tokens": 1},
            },
        ]
    ) as server:
        result = run_dialog(
            root,
            base_env(home, server.url),
            "probe\nagain\n/q\n",
            "--detail",
            "full",
            binary=binary,
        )
        assert_true(result.returncode == 0, result.stderr)
        # Each answer lists its sources; the footer counts the searches.
        assert_true("grounded\nSources:" in result.stdout, result.stdout)
        assert_true("https://example.com/source" in result.stdout, result.stdout)
        assert_true("1 searches" in result.stdout, result.stdout)
        assert_true("legacy\nSources:" in result.stdout, result.stdout)
        assert_true("https://example.com/legacy" in result.stdout, result.stdout)


# Auto approval asks a decision model, and what it cannot decide goes to a person.
DECISION_BARS = {"judge-model": {"allow": 0.6, "deny": 0.95, "veto": 0.7}}


def decision_providers(url, supports=("decisions",), **options):
    """A provider that declares decision models, served by a mock at `url`."""
    return {
        "judge": {
            "base_url": url,
            "api_key": "review-key",
            "supports": list(supports),
            "options": {
                "decisions_url": url + "/decisions",
                "decisions_model": "judge-model",
                "decision_bars": DECISION_BARS,
                **options,
            },
        }
    }


def decision_answers(allow, deny=0.0, questions=None, **reasons):
    """Answers to `questions` (a call's by default)."""
    names = (
        [name for name, question in questions.items() if question["type"] == "noul"]
        if questions
        else ["destructive", "beyond_request", "sends_data_off_machine", "touches_secrets"]
    )
    answers = {
        "permission": {
            "type": "choice",
            "choice": "allow" if allow >= deny else "deny",
            "confidence": max(allow, deny),
            "probabilities": {"allow": allow, "ask": 1 - allow - deny, "deny": deny},
        }
    }
    for name in names:
        answers[name] = {"type": "noul", "noul": reasons.get(name, 0.0)}
    return {"answers": answers, "usage": {"input_tokens": 7, "output_tokens": 1, "cost": 0.0001}}


def review_env(home, model_url, review_url, **provider):
    """Auto mode with the model on one provider and the reviewer named on another."""
    env = provider_env(
        home, model_url, decision_providers(review_url, **provider), model="test/test"
    )
    env["UAGENT_APPROVAL"] = "auto"
    env["UAGENT_PERMISSION_MODEL"] = "judge/"
    return env


def auto_review_run(
    root, home, binary, calls, reviewer, *, finish=None, environment=None, **provider
):
    """One headless turn in Auto mode judged by the mock reviewer: the envelope,
    the model's last view of a tool result and the reviewer's requests."""
    seen = {}

    def last(_, body):
        seen["tool"] = tool_results(body["messages"])[-1]
        return event({"content": "auto-review-done"})

    with Server([reviewer]) as permission_server:
        with Server([*calls, finish or last]) as model_server:
            env = review_env(home, model_server.url, permission_server.url, **provider)
            env.update(environment or {})
            result = run(root, env, "--json", "-p", "go", binary=binary)
            envelope = json.loads(result.stdout)
            assert_true(result.returncode == 0, (result.stderr, envelope))
            assert_true(envelope["answer"] == "auto-review-done", envelope)
            return envelope, seen.get("tool", ""), list(permission_server.requests)


def write_call(path, content="x", call_id="call-1"):
    return tool_call("write_file", {"path": str(path), "content": content}, call_id=call_id)


def judged_call(path, content="x", call_id="call-1"):
    """A call Auto puts to the reviewer: a command, since a file tool's change
    inside the folder runs unjudged."""
    command = f"printf %s {shlex.quote(content)} > {shlex.quote(str(path))}"
    return tool_call("run", {"command": command}, call_id=call_id)


def test_auto_permission_reviewer_allows_and_accounts(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "reviewed.txt"

    def reviewer(handler, body):
        assert_true(body["model"] == "judge-model", body)
        assert_true(body["state"]["tool"] == "run", body)
        assert_true(body["state"]["user_request"] == "go", body)
        assert_true(
            set(body["questions"])
            == {
                "permission",
                "destructive",
                "beyond_request",
                "sends_data_off_machine",
                "touches_secrets",
            },
            body,
        )
        assert_true(
            set(body["questions"]["permission"]["criteria"]) == {"allow", "ask", "deny"}, body
        )
        # This endpoint declares neither provider preferences nor sessions.
        assert_true("provider" not in body and "session_id" not in body, body)
        write_json_response(handler, decision_answers(0.9, 0.0, destructive=0.1))

    envelope, tool, requests = auto_review_run(
        root, home, binary, [judged_call(target, "approved")], reviewer
    )
    assert_true(target.read_text() == "approved", (target, tool))
    assert_true(len(requests) == 1, requests)
    assert_true(requests[0][0]["Authorization"] == "Bearer review-key", requests[0][0])
    assert_true(envelope["usage"]["input"] >= 7, envelope)
    assert_true(envelope["usage"]["cost_reported"], envelope)
    assert_true(any("permission_review" in route for route in envelope["routes"]), envelope)


def test_auto_permission_review_is_asked_once_per_action_in_a_turn(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "memo.txt"

    def denies(handler, _):
        write_json_response(handler, decision_answers(0.0, 0.95))

    # The model repeats the refused call; the reviewer is not asked again.
    _, tool, requests = auto_review_run(
        root,
        home,
        binary,
        [judged_call(target, call_id="first"), judged_call(target, call_id="second")],
        denies,
    )
    assert_true("refused this action" in tool, tool)
    assert_true(len(requests) == 1, requests)
    assert_true(not target.exists(), target)


def test_auto_permission_reviewer_bars(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "bars.txt"

    # A risk reason at its bar forces the question, however sure the allow is;
    # with nobody to ask, the call is refused and the model is told why.
    def sure_but_risky(handler, _):
        write_json_response(handler, decision_answers(0.99, 0.0, sends_data_off_machine=0.7))

    def unsure(handler, _):
        write_json_response(handler, decision_answers(0.59))

    for reviewer in (sure_but_risky, unsure):
        _, tool, _ = auto_review_run(root, home, binary, [judged_call(target)], reviewer)
        assert_true("could not decide" in tool and "user denied" not in tool, tool)
        assert_true(not target.exists(), target)

    # The bars are data of the endpoint: the same 0.9 that the ordinary bars
    # allow asks under a row that wants 0.99.
    def fairly_sure(handler, _):
        write_json_response(handler, decision_answers(0.9))

    def sure(handler, _):
        write_json_response(handler, decision_answers(0.99))

    strict = {"judge-model": {"allow": 0.99, "deny": 0.95, "veto": 0.7}}
    _, tool, _ = auto_review_run(
        root, home, binary, [judged_call(target)], fairly_sure, decision_bars=strict
    )
    assert_true("could not decide" in tool and not target.exists(), tool)
    auto_review_run(root, home, binary, [judged_call(target)], sure, decision_bars=strict)
    assert_true(target.read_text() == "x", target)


def test_auto_permission_card_shows_the_reasons(root, home, *, binary):
    require_sandbox(root, home, binary=binary)

    # What the person is asked comes with the reasons that made it a question,
    # by probability, and the bar they fell on.
    def reviewer(handler, _):
        write_json_response(
            handler,
            decision_answers(0.99, 0.0, sends_data_off_machine=0.7, beyond_request=0.55),
        )

    with Server([reviewer]) as permission_server:
        with Server([judged_call(root / "card.txt"), event({"content": "card-ok"})]) as model:
            env = review_env(home, model.url, permission_server.url)
            code, output = run_pty(
                root,
                env,
                [(b"go\n", b"approval needed:"), (b"n\n", b"card-ok"), (b"/q\n", None)],
                args=("--plain",),
                startup_marker=b"",
                binary=binary,
            )
    assert_true(code == 0, output[-2000:])
    for text in (
        b"Risk: runs commands - beyond what you asked 55% - sends data off this machine 70%",
        b"Auto review sends data off this machine 70% reaches the 70% that asks",
    ):
        assert_true(text in output, output[-2000:])
    assert_true(not (root / "card.txt").exists(), output[-2000:])


def test_auto_permission_reviewer_judges_against_the_first_request_too(root, home, *, binary):
    """A later message narrows what was asked; the reviewer reads both, so an
    action the first request covers is not judged against the note alone."""
    require_sandbox(root, home, binary=binary)
    target = root / "reviewed.txt"
    seen = []

    def reviewer(handler, body):
        seen.append(body["state"]["user_request"])
        write_json_response(handler, decision_answers(0.99))

    with Server([reviewer]) as permission_server:
        with Server(
            [
                event({"content": "noted"}),
                judged_call(target, "approved"),
                event({"content": "written"}),
            ]
        ) as model_server:
            env = review_env(home, model_server.url, permission_server.url)
            result = run_dialog(
                root, env, "write reviewed.txt\nalso keep it short\n/q\n", binary=binary
            )
            assert_true(result.returncode == 0, result.stderr)
            assert_true(target.read_text() == "approved", result.stdout)
            assert_true(len(seen) == 1, seen)
            # The latest message leads, so a cut for length never loses it.
            assert_true(
                0 <= seen[0].find("also keep it short") < seen[0].find("write reviewed.txt"), seen
            )


def test_auto_permission_reviewer_errors_in_words(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "must-not-exist.txt"
    for status, message, words in [
        (402, "insufficient credits", "has no credit"),
        (401, "bad key", "API key was refused"),
        (413, "too big", "too large"),
        (404, "No endpoints found matching your data policy", "data policy"),
    ]:

        def failing(handler, _, status=status, message=message):
            write_json_response(
                handler, {"error": {"code": status, "message": message}}, status=status
            )

        _, tool, requests = auto_review_run(root, home, binary, [judged_call(target)], failing)
        assert_true(words in tool, (status, tool))
        assert_true(len(requests) == 1, (status, requests))
        assert_true(not target.exists(), target)


def test_auto_permission_reviewer_needs_an_address(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "no-address.txt"

    def never(*_):
        raise AssertionError("no address, no request")

    _, tool, requests = auto_review_run(
        root, home, binary, [judged_call(target)], never, decisions_url="decide"
    )
    assert_true("not an address" in tool and requests == [], (tool, requests))
    assert_true(not target.exists(), target)


def test_auto_permission_reviewer_privacy_and_session(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    private = root / "private.txt"
    open_ = root / "open.txt"
    declared = ("decisions", "provider_routing", "session_passthrough")

    def reviewer(handler, body):
        assert_true(body["provider"] == {"zdr": True, "data_collection": "deny"}, body)
        # A hash of the session, never its id.
        assert_true(len(body["session_id"]) == 16, body)
        write_json_response(handler, decision_answers(0.9))

    auto_review_run(root, home, binary, [judged_call(private)], reviewer, supports=declared)

    # The endpoint's option turns the retention filter off; the session hash stays.
    def unfiltered(handler, body):
        assert_true("provider" not in body and len(body["session_id"]) == 16, body)
        write_json_response(handler, decision_answers(0.9))

    auto_review_run(
        root,
        home,
        binary,
        [judged_call(open_)],
        unfiltered,
        supports=declared,
        decisions_private=False,
    )
    assert_true(private.exists() and open_.exists(), (private, open_))


def test_auto_permission_reviewer_rechecks_after_user_restriction(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "twice.txt"
    seen = []

    def reviewer(handler, body):
        seen.append(body["state"]["user_request"])
        answer = decision_answers(0.9) if len(seen) == 1 else decision_answers(0.0, 0.99)
        write_json_response(handler, answer)

    def repeat(_, body):
        assert_true("stop writing" in json.dumps(body["messages"]), body)
        target.write_text("preserve this later change")
        return judged_call(target, "again", "second")

    def finish(_, body):
        result = tool_results(body["messages"])[-1]
        assert_true("automatic permission review refused" in result, result)
        return event({"content": "restriction respected"})

    with Server([reviewer]) as permission_server:
        with Server(
            [judged_call(target, "again", "first"), event({"content": "written"}), repeat, finish]
        ) as model_server:
            env = review_env(home, model_server.url, permission_server.url)
            result = run_dialog(root, env, "write twice.txt\nstop writing\n/q\n", binary=binary)
    assert_true(result.returncode == 0, result.stderr)
    assert_true(len(seen) == 2 and seen[1].startswith("stop writing"), seen)
    assert_true(target.read_text() == "preserve this later change", target.read_text())


def test_auto_permission_review_pauses_after_three_refusals_in_a_row(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    seen = []

    def reviewer(handler, body):
        seen.append(body["state"]["tool"])
        write_json_response(handler, decision_answers(0.0, 0.99))

    calls = [judged_call(root / f"refused-{n}.txt", call_id=f"call-{n}") for n in range(4)]
    _, tool, _ = auto_review_run(root, home, binary, calls, reviewer)
    # The fourth goes to a person, and with nobody here it is refused unjudged.
    assert_true(len(seen) == 3, seen)
    assert_true("nobody is here" in tool, tool)
    assert_true(not any((root / f"refused-{n}.txt").exists() for n in range(4)), root)


def test_auto_permission_never_reviews_outside_the_folder(root, home, *, binary):
    outside = root.parent / (root.name + "-outside.txt")

    def must_not_be_asked(*_):
        raise AssertionError("the reviewer was asked about a path outside the folder")

    _, tool, requests = auto_review_run(
        root, home, binary, [write_call(outside)], must_not_be_asked
    )
    assert_true(requests == [], requests)
    assert_true(not outside.exists(), outside)
    assert_true("not approved" in tool, tool)


def test_auto_permission_never_reviews_commands_without_a_sandbox(root, home, *, binary):
    def must_not_be_asked(*_):
        raise AssertionError("the reviewer was asked about a command with no sandbox")

    _, tool, requests = auto_review_run(
        root,
        home,
        binary,
        [tool_call("run", {"command": "echo hi"})],
        must_not_be_asked,
        environment={"UAGENT_SANDBOX": "off"},
    )
    assert_true(requests == [], requests)
    assert_true("not approved" in tool, tool)


def test_auto_permission_without_decision_endpoint_asks(root, home, *, binary):
    require_sandbox(root, home, binary=binary)
    target = root / "must-not-exist.txt"

    def finish(_, body):
        # The model hears who refused, and that it was not the user.
        refused = tool_results(body["messages"])[-1]
        assert_true("automatic permission review" in refused, refused)
        assert_true("serves decision models" in refused, refused)
        assert_true("user denied" not in refused, refused)
        return event({"content": "review-failed-closed"})

    with Server([judged_call(target, "not approved"), finish]) as model_server:
        env = base_env(home, model_server.url)
        env["UAGENT_APPROVAL"] = "auto"
        result = run(root, env, "--json", "-p", "write it", binary=binary)
        envelope = json.loads(result.stdout)
        assert_true(result.returncode == 0, (result.stderr, envelope))
        assert_true(envelope["answer"] == "review-failed-closed", envelope)
        assert_true(not target.exists(), target)


def test_auto_permission_review_stays_on_the_conversations_provider(root, home, *, binary):
    """A decision endpoint among the providers is sent nothing of a
    conversation on another one until the setting names it."""
    require_sandbox(root, home, binary=binary)
    target = root / "elsewhere.txt"

    def never(*_):
        raise AssertionError("a provider nobody named was sent the command")

    def finish(_, body):
        refused = tool_results(body["messages"])[-1]
        assert_true("approval.reviewerModel to judge/" in refused, refused)
        return event({"content": "asked"})

    with Server([never]) as permission_server:
        with Server([judged_call(target), finish]) as model_server:
            env = review_env(home, model_server.url, permission_server.url)
            del env["UAGENT_PERMISSION_MODEL"]
            result = run(root, env, "--json", "-p", "write it", binary=binary)
            envelope = json.loads(result.stdout)
            assert_true(result.returncode == 0, (result.stderr, envelope))
            assert_true(envelope["answer"] == "asked", envelope)
            assert_true(permission_server.requests == [] and not target.exists(), target)


def search_env(home, model_server, search_server, **extra):
    """The environment that routes web_search to `search_server`, the model to `model_server`."""
    env = base_env(home, model_server.url)
    env.update(
        {
            "UAGENT_WEB_SEARCH_BACKEND": "auto",
            "UAGENT_PROVIDERS": json.dumps(
                {
                    "test": {"base_url": model_server.url, "supports": OPENROUTER_SUPPORTS},
                    "search": {
                        "base_url": search_server.url,
                        "api_key": "search-key",
                        "supports": OPENROUTER_SUPPORTS,
                    },
                }
            ),
            "UAGENT_WEB_SEARCH_MODEL": "search/search-model",
            **extra,
        }
    )
    return env


def test_openrouter_named_search_contract_and_errors(root, home, *, binary):
    citation = {
        "type": "url_citation",
        "url_citation": {"url": "https://example.com/current", "title": "Current"},
    }

    def successful_search(_, body):
        assert_true(body["model"] == "search-model", body)
        assert_true([tool["type"] for tool in body["tools"]] == ["openrouter:web_search"], body)
        return event(
            {"content": "grounded answer", "annotations": [citation]},
            usage={
                "prompt_tokens": 5,
                "completion_tokens": 2,
                "server_tool_use_details": {"web_search_requests": 2},
            },
        )

    def rejected_search(handler, _):
        write_json_response(handler, {"error": {"message": "rate limited"}}, status=429)

    def ask_again(_, body):
        result = tool_results(body["messages"])[-1]
        assert_true("grounded answer" in result, result)
        assert_true("https://example.com/current" in result, result)
        return tool_call("web_search", {"queries": ["failure probe"]}, call_id="search-2")

    def finish(_, body):
        result = tool_results(body["messages"])[-1]
        assert_true("web_search HTTP 429: rate limited" in result, result)
        return event({"content": "search-contract-ok"})

    with Server([successful_search, rejected_search], repeat_last=True) as search_server:
        with Server(
            [
                tool_call("web_search", {"queries": ["current fact"]}),
                ask_again,
                finish,
            ]
        ) as model_server:
            env = search_env(home, model_server, search_server)
            result = run(root, env, "--yolo", "--json-stream", "-p", "search", binary=binary)
            records = [json.loads(line) for line in result.stdout.splitlines()]
            assert_true(result.returncode == 0, (result.stderr, records))
            assert_true(records[-1]["data"]["answer"] == "search-contract-ok", records[-1])
            usage = next(r["data"]["usage"] for r in records if r["type"] == "usage")
            assert_true(usage["web_searches"] == 2, usage)
            receipt = next(r["data"] for r in records if r["type"] == "tool.result")
            assert_true(receipt["body_kind"] == "link", receipt)
            assert_true(receipt["parts"][0]["kind"] == "markdown", receipt)
            assert_true("grounded answer" in receipt["parts"][0]["text"], receipt)
            assert_true(
                receipt["parts"][1]
                == {"kind": "source", "url": "https://example.com/current", "title": "Current"},
                receipt,
            )
            assert_true("Source evidence:" in receipt["result"], receipt)
            assert_true(
                all(
                    function_names(body) >= {"web_search"}
                    and all(tool.get("type") == "function" for tool in body.get("tools", []))
                    for _, body in model_server.requests
                ),
                model_server.requests,
            )


def test_web_search_retries_respect_turn_deadline(root, home, *, binary):
    def busy(handler, _):
        data = json.dumps({"error": {"message": "fixture busy"}}).encode()
        handler.send_response(503)
        handler.send_header("Content-Type", "application/json")
        handler.send_header("Content-Length", str(len(data)))
        handler.send_header("Retry-After", "60")
        handler.end_headers()
        handler.wfile.write(data)

    def finish(_, body):
        result = tool_results(body["messages"])[-1]
        assert_true("fixture busy" in result, result)
        return event({"content": "search-budget-ok"})

    with Server([busy]) as search_server:
        with Server(
            [tool_call("web_search", {"queries": ["deadline probe"]}), finish]
        ) as model_server:
            env = search_env(
                home, model_server, search_server, UAGENT_MAX_TURN_SECONDS=str(int(budget(2)))
            )
            started = time.monotonic()
            result = run(root, env, "--yolo", "-p", "search", timeout=8, binary=binary)
            assert_true(result.returncode == 0, (result.stdout, result.stderr))
            assert_true(result.stdout.strip() == "search-budget-ok", result.stdout)
            assert_true(len(search_server.requests) == 1, search_server.requests)
            assert_true(time.monotonic() - started < budget(6), result.stderr)


def test_web_search_slow_response_respects_turn_deadline(root, home, *, binary):
    finished = threading.Event()

    def retry(handler, _):
        write_json_response(handler, {"error": {"message": "retry once"}}, status=503)

    def busy(handler, _):
        finished.wait(budget(8))
        try:
            write_json_response(handler, {"choices": []})
        except (BrokenPipeError, ConnectionResetError):
            pass

    def finish(_, body):
        result = tool_results(body["messages"])[-1]
        assert_true("timeout" in result.lower() or "deadline" in result.lower(), result)
        return event({"content": "search-budget-ok"})

    with Server([retry, busy], repeat_last=True) as search_server:
        with Server(
            [tool_call("web_search", {"queries": ["deadline probe"]}), finish]
        ) as model_server:
            env = search_env(
                home, model_server, search_server, UAGENT_MAX_TURN_SECONDS=str(int(budget(4)))
            )
            started = time.monotonic()
            result = run(root, env, "--yolo", "-p", "search", timeout=8, binary=binary)
            finished.set()
            assert_true(result.returncode == 0, (result.stdout, result.stderr))
            assert_true(result.stdout.strip() == "search-budget-ok", result.stdout)
            assert_true(len(search_server.requests) == 2, search_server.requests)
            assert_true(time.monotonic() - started < budget(6), result.stderr)


def test_openrouter_reasoning_details_survive_tool_step(root, home, *, binary):
    details = [
        {
            "type": "reasoning.text",
            "index": 0,
            "text": "provider thought",
            "signature": "opaque-signature",
        }
    ]

    def verify_tool_step(_, body):
        assistant = next(
            message
            for message in body["messages"]
            if message.get("role") == "assistant" and message.get("tool_calls")
        )
        return event(
            {
                "content": (
                    "openrouter-replay-ok"
                    if assistant.get("reasoning_details") == details
                    else "openrouter-replay-bad"
                )
            }
        )

    first = event(
        {
            "reasoning_details": details,
            "tool_calls": [
                {
                    "index": 0,
                    "id": "reasoning-call",
                    "function": {
                        "name": "read_path",
                        "arguments": json.dumps({"path": "."}),
                    },
                }
            ],
        },
        finish="tool_calls",
    )
    with Server([first, verify_tool_step]) as server:
        env = base_env(home, server.url)
        env["UAGENT_PROVIDERS"] = test_providers(server.url, supports=OPENROUTER_SUPPORTS)
        result = run(root, env, "-p", "inspect", binary=binary)
        assert_true(result.returncode == 0, result.stderr)
        assert_true(result.stdout.strip() == "openrouter-replay-ok", result.stdout)


def test_provider_context_overflow_compacts_once(root, home, *, binary):
    prompt = "preserve-overflow-goal " + ("evidence " * 2500)

    def reject(handler, _):
        write_json_response(
            handler,
            {
                "error": {
                    "type": "invalid_request_error",
                    "code": "context_length_exceeded",
                    "message": "input exceeds the context window",
                    "param": "input",
                }
            },
            status=400,
        )

    def compact(_, body):
        serialized = json.dumps(body["messages"])
        assert_true("Summarize the bounded transcript" in serialized, serialized)
        assert_true("preserve-overflow-goal" in serialized, serialized)
        assert_true("tools" not in body, body)
        assert_true(len(serialized) < 300_000, len(serialized))
        return event({"content": "preserved goal and current state"})

    def recovered(_, body):
        serialized = json.dumps(body["messages"])
        assert_true("model-generated context summary" in serialized, serialized)
        assert_true("preserve-overflow-goal" in serialized, serialized)
        assert_true("harness continuation after context compaction" not in serialized, serialized)
        return event({"content": "context-recovery-ok"})

    with Server([reject, compact, recovered]) as server:
        result = run(root, base_env(home, server.url), "-p", prompt, timeout=15, binary=binary)
        assert_true(result.returncode == 0, (result.stdout, result.stderr))
        assert_true(result.stdout.strip() == "context-recovery-ok", result.stdout)
        assert_true(len(server.requests) == 3, server.requests)

    def reject_413(handler, _):
        write_json_response(handler, {"error": "request too large"}, status=413)

    # If the bounded compaction request is also rejected, do not loop or replay
    # the original request. A later user turn can retry deliberately.
    with Server([reject_413]) as server:
        failed = run(root, base_env(home, server.url), "-p", prompt, timeout=15, binary=binary)
        assert_true(failed.returncode == 1, (failed.stdout, failed.stderr))
        assert_true(len(server.requests) == 2, server.requests)


def test_model_route_switch(root, home, *, binary):
    first = Server([event({"content": "wrong-provider"})])

    def switched(_, body):
        valid = (
            body.get("model") == "model-b"
            and body.get("reasoning_effort") == "high"
            and body.get("max_tokens") == 16000
        )
        return event({"content": "route-ok" if valid else "route-bad"})

    second = Server([switched])
    providers = two_route_providers(first.url, second.url)
    providers["second"]["models"]["fast"]["context"] = 8192
    try:
        env = provider_env(home, first.url, providers, "first/main")
        # Unset, the cap is omitted so the provider applies its own maximum;
        # the switched route still has to carry it.
        env["UAGENT_MAX_TOKENS"] = "16000"
        result = run_dialog(
            root, env, "/model all\n2\n/effort default\n/effort high\nprobe\n/q\n", binary=binary
        )
        assert_true(result.returncode == 0, result.stderr)
        assert_true("first/main" in result.stdout and "second/fast" in result.stdout, result.stdout)
        assert_true("effort provider default" in result.stdout, result.stdout)
        assert_true("route-ok" in result.stdout, result.stdout)
        assert_true(not first.requests, first.requests)
        auth = second.requests[0][0].get("Authorization")
        assert_true(auth == "Bearer key-b", auth)
    finally:
        first.close()
        second.close()


def test_routing_suffix_in_a_model_id_is_sent_as_written(root, home, *, binary):
    router = Server([event({"content": "nitro-ok"}), event({"content": "floor-ok"})])
    providers = {
        "router": {
            "base_url": router.url,
            "api_key": "router-key",
            "supports": OPENROUTER_SUPPORTS,
            "models": {"main": "vendor/model:nitro"},
        },
    }
    try:
        env = provider_env(home, router.url, providers, "router/main")
        result = run_dialog(
            root,
            env,
            "one\n/model router/vendor/model:floor\ntwo\n/variant\n/q\n",
            binary=binary,
        )
        assert_true(result.returncode == 0, result.stderr)
        for reply in ("nitro-ok", "floor-ok"):
            assert_true(reply in result.stdout, result.stdout)
        bodies = [body for _, body in router.requests]
        assert_true(
            [body.get("model") for body in bodies] == ["vendor/model:nitro", "vendor/model:floor"],
            bodies,
        )
        session_ids = [body.get("session_id") for body in bodies]
        assert_true(all(session_ids) and len(set(session_ids)) == 2, session_ids)
    finally:
        router.close()


def test_dynamic_provider_catalog_and_model(root, home, *, binary):
    active_catalog = {"data": [{"id": "active-live"}]}
    first = Server(
        [event({"content": "original-route-ok"})],
        get_response=active_catalog,
    )

    def switched(handler, body):
        valid = (
            body.get("model") == "gpt-live"
            and handler.headers.get("Authorization") == "Bearer key-b"
            and "reasoning_effort" not in body
        )
        return event({"content": "dynamic-route-ok" if valid else "dynamic-route-bad"})

    catalog = {"data": [{"id": "gpt-live", "context_length": 16384}]}
    second = Server([switched], get_response=catalog)
    providers = {
        "second": {
            "base_url": second.url,
            "api_key": "key-b",
            "context": 16384,
        }
    }
    try:
        env = provider_env(home, first.url, providers, "test/active-live")
        # A raw startup route may accept an explicit effort. A later catalog
        # route with no advertised effort support replaces that state.
        env["UAGENT_REASONING_EFFORT"] = "high"
        catalog_result = run_dialog(root, env, "/model live\n\x1b\nprobe\n/q\n", binary=binary)
        assert_true(catalog_result.returncode == 0, catalog_result.stderr)
        assert_true(
            "searching all model catalogs for live" in catalog_result.stdout,
            catalog_result.stdout,
        )
        assert_true("second/gpt-live" in catalog_result.stdout, catalog_result.stdout)
        assert_true("active-live" in catalog_result.stdout, catalog_result.stdout)
        assert_true("keeping test/active-live" in catalog_result.stdout, catalog_result.stdout)
        assert_true("original-route-ok" in catalog_result.stdout, catalog_result.stdout)
        assert_true(len(first.requests) == 1, first.requests)

        wildcard = run_dialog(root, env, "/model second/*\n\x1b\n/q\n", binary=binary)
        assert_true(wildcard.returncode == 0, wildcard.stderr)
        assert_true("second/gpt-live" in wildcard.stdout, wildcard.stdout)

        selected = run_dialog(root, env, "/model gpt-live\n1\nprobe\n/q\n", binary=binary)
        assert_true(selected.returncode == 0, selected.stderr)
        assert_true("dynamic-route-ok" in selected.stdout, selected.stdout)
        assert_true(len(second.get_requests) == 3, second.get_requests)

        # A catalog route named as the configured model starts a fresh run.
        restart_env = provider_env(home, first.url, providers, "second/gpt-live")
        restarted = run(root, restart_env, "-p", "probe", binary=binary)
        assert_true(restarted.returncode == 0, restarted.stderr)
        assert_true(restarted.stdout.strip() == "dynamic-route-ok", restarted.stdout)
        assert_true(len(first.requests) == 1, first.requests)

        # Direct /model discovers the same window as the catalog picker.
        # Changing only the effort keeps it without another catalog request.
        providers["second"].pop("context")
        direct_env = provider_env(home, first.url, providers, "test/active-live")
        probes = len(second.get_requests)
        direct = run_dialog(
            root,
            direct_env,
            "/model second/gpt-live\n/model second/gpt-live:high\n/q\n",
            binary=binary,
        )
        assert_true(direct.returncode == 0, direct.stderr)
        assert_true(len(second.get_requests) == probes, second.get_requests)
    finally:
        first.close()
        second.close()


def test_configured_alias_keeps_catalog_efforts(root, home, *, binary):
    efforts = ["low", "medium", "high", "xhigh", "max"]
    catalog = {"data": [{"id": "gpt-live", "supported_reasoning_efforts": efforts}]}
    with Server([event({"content": "catalog-efforts-ok"})], get_response=catalog) as server:
        providers = {
            "local": {
                "base_url": server.url,
                "context": 16384,
                "models": {"main": {"id": "gpt-live"}},
            }
        }
        env = provider_env(home, server.url, providers, "local/main")
        result = run_dialog(
            root,
            env,
            "/effort none\n/effort minimal\n/model local/main:high\nprobe\n/q\n",
            binary=binary,
        )
        assert_true(result.returncode == 0, result.stderr)
        assert_true("catalog-efforts-ok" in result.stdout, result.stdout)
        assert_true(len(server.get_requests) == 1, server.get_requests)
        assert_true(server.requests[0][1]["reasoning_effort"] == "high", server.requests)
        assert_true(result.stdout.count("not supported") >= 2, result.stdout)


def test_catalog_default_effort_applies_when_none_is_chosen(root, home, *, binary):
    catalog = {
        "data": [
            {
                "id": "gpt-live",
                "supported_reasoning_efforts": ["low", "high"],
                "default_parameters": {"reasoning_effort": "low"},
            }
        ]
    }
    with Server([event({"content": "ok"})] * 2, get_response=catalog) as server:
        providers = {"local": {"base_url": server.url}}
        for model in ("local/gpt-live", "local/gpt-live:high"):
            env = provider_env(home, server.url, providers, model)
            # A configured window starts without reading the catalogue.
            env.pop("UAGENT_CONTEXT")
            result = run(root, env, "-p", "probe", binary=binary)
            assert_true(result.returncode == 0, result.stderr)
        assert_true(
            [body.get("reasoning_effort") for _, body in server.requests] == ["low", "high"],
            server.requests,
        )


def test_model_choice_is_the_conversations_until_saved_for_all(root, home, *, binary):
    first = Server([event({"content": "configured-model-ok"})] * 3)

    def chosen(_, body):
        valid = body.get("model") == "model-b" and body.get("reasoning_effort") == "medium"
        return event({"content": "chosen-model-ok" if valid else "chosen-model-bad"})

    second = Server([chosen] * 2)
    providers = two_route_providers(first.url, second.url)
    providers["second"]["context"] = 8192
    try:
        choose_env = provider_env(home, first.url, providers, "first/main")
        picked = run_dialog(root, choose_env, "/model second/fast\n/config\n/q\n", binary=binary)
        assert_true(picked.returncode == 0, picked.stderr)
        # The choice is this conversation's: the setting at its scope, saved
        # nowhere else.
        assert_true("UAGENT_MODEL = second/model-b:medium" in picked.stdout, picked.stdout)
        assert_true("conversation" in picked.stdout, picked.stdout)
        assert_true(not saved_settings(home), "choice left the conversation")

        fresh_env = provider_env(home, first.url, providers)
        # A fresh run knows nothing of it: with no model configured it says so.
        fresh = run(root, fresh_env, "-p", "probe", binary=binary)
        assert_true(
            fresh.returncode != 0 and "no model set" in fresh.stdout + fresh.stderr,
            fresh.stdout + fresh.stderr,
        )
        assert_true(not second.requests, second.requests)

        # Saved for all conversations only when asked.
        kept = run_dialog(root, choose_env, "/model second/fast --default\n/q\n", binary=binary)
        assert_true("also the model of new conversations" in kept.stdout, kept.stdout)
        assert_true(
            saved_settings(home) == {"model": "second/model-b:medium"}, saved_settings(home)
        )
        started = run(root, fresh_env, "-p", "probe", binary=binary)
        assert_true(started.stdout.strip() == "chosen-model-ok", started.stdout + started.stderr)

        # The environment still decides over the saved setting.
        override_env = dict(fresh_env)
        override_env["UAGENT_MODEL"] = "first/main"
        overridden = run(root, override_env, "-p", "probe", binary=binary)
        assert_true(overridden.stdout.strip() == "configured-model-ok", overridden.stdout)
    finally:
        first.close()
        second.close()


def test_an_overloaded_provider_is_tried_again(root, home, *, binary):
    """A proxy reports its upstream's overload inside the stream. Nothing was
    said yet, so the request is repeated and the turn goes on."""
    overloaded = (
        "Codex response failed: {'type': 'service_unavailable_error', 'code': "
        "'server_is_overloaded', 'headers': {'x-retry-metadata': 'NO_MORE_RETRY'}, "
        "'message': 'Our servers are currently overloaded. Please try again later.', "
        "'param': None}"
    )
    opened = {
        "type": "response.created",
        "sequence_number": 0,
        "response": {
            "id": "resp_1",
            "object": "response",
            "status": "in_progress",
            "model": "m",
            "output": [],
            "usage": None,
            "error": None,
            "incomplete_details": None,
        },
    }

    def busy(handler, _):
        write_sse_sequence(
            handler,
            [
                opened,
                {
                    "type": "error",
                    "sequence_number": 1,
                    "code": "upstream_error",
                    "message": overloaded,
                    "param": None,
                },
            ],
        )

    def answer(handler, _):
        write_sse_sequence(
            handler,
            [
                opened,
                {"type": "response.output_text.delta", "delta": "after-overload-ok"},
                {
                    "type": "response.completed",
                    "response": {
                        "status": "completed",
                        "usage": {"input_tokens": 8, "output_tokens": 3},
                    },
                },
            ],
        )

    with Server([busy, busy, answer]) as server:
        env = base_env(home, server.url)
        env["UAGENT_PROVIDERS"] = test_providers(server.url, wire_api="responses")
        result = run(root, env, "--json", "-p", "go", timeout=60, binary=binary)
        envelope = json.loads(result.stdout.strip().splitlines()[-1])
        assert_true(envelope["answer"] == "after-overload-ok", envelope)
        assert_true(len(server.requests) == 3, len(server.requests))


def test_provider_responses_function_replay(root, home, *, binary):
    # The replayed function_call lists the workspace, so it needs an entry to
    # list: an empty directory reports itself as empty and never gets there.
    (root / "listed.txt").write_text("x\n", encoding="utf-8")

    def first(handler, body):
        assert_true(handler.path == "/v1/responses", handler.path)
        assert_true(handler.headers.get("Authorization") == "Bearer response-key", handler.headers)
        assert_true("input" in body and "messages" not in body, body)
        assert_true(body.get("include") == ["reasoning.encrypted_content"], body)
        # A route that can search offers the function like any other tool.
        assert_true(all(tool.get("type") == "function" for tool in body["tools"]), body["tools"])
        assert_true("web_search" in {tool["name"] for tool in body["tools"]}, body["tools"])
        write_sse_sequence(
            handler,
            [
                {
                    "type": "response.output_item.done",
                    "output_index": 0,
                    "item": {
                        "type": "reasoning",
                        "id": "reasoning-1",
                        "encrypted_content": "opaque-reasoning",
                    },
                },
                {
                    "type": "response.output_item.added",
                    "output_index": 1,
                    "item": {
                        "type": "function_call",
                        "call_id": "call-1",
                        "name": "read_path",
                        "arguments": "",
                    },
                },
                {
                    "type": "response.function_call_arguments.done",
                    "output_index": 1,
                    "call_id": "call-1",
                    "arguments": json.dumps({"path": "."}),
                },
                {
                    "type": "response.output_item.done",
                    "output_index": 1,
                    "item": {
                        "type": "function_call",
                        "call_id": "call-1",
                        "name": "read_path",
                        "arguments": json.dumps({"path": "."}),
                    },
                },
                {
                    "type": "response.completed",
                    "response": {
                        "status": "completed",
                        "usage": {"input_tokens": 4, "output_tokens": 2},
                    },
                },
            ],
        )

    def second(handler, body):
        assert_true(body.get("include") == ["reasoning.encrypted_content"], body)
        item_types = [item.get("type") for item in body["input"]]
        assert_true("reasoning" in item_types, body["input"])
        assert_true(item_types.count("function_call") == 1, body["input"])
        assert_true("function_call_output" in item_types, body["input"])
        reasoning = next(item for item in body["input"] if item.get("type") == "reasoning")
        assert_true(reasoning.get("encrypted_content") == "opaque-reasoning", reasoning)
        output = next(item for item in body["input"] if item.get("type") == "function_call_output")
        assert_true("entries" in output.get("output", ""), output)
        write_sse_sequence(
            handler,
            [
                {"type": "response.output_text.delta", "delta": "responses-native-ok"},
                {
                    "type": "response.output_text.annotation.added",
                    "annotation": {
                        "type": "url_citation",
                        "url": "https://example.com/responses",
                        "title": "Responses source",
                    },
                },
                {
                    "type": "response.completed",
                    "response": {
                        "status": "completed",
                        "usage": {"input_tokens": 8, "output_tokens": 3},
                    },
                },
            ],
        )

    with Server([first, second]) as server:
        env = base_env(home, server.url)
        env.update(
            {
                "UAGENT_PROVIDERS": test_providers(
                    server.url,
                    api_key="response-key",
                    wire_api="responses",
                    supports=["hosted_search"],
                ),
                "UAGENT_WEB_SEARCH_BACKEND": "auto",
            }
        )
        result = run(root, env, "--yolo", "--json", "-p", "inspect", binary=binary)
        envelope = json.loads(result.stdout)
        assert_true(result.returncode == 0, (result.stderr, envelope))
        assert_true(envelope["answer"].startswith("responses-native-ok"), envelope)
        assert_true(len(server.requests) == 2, server.requests)
        sessions = {headers.get("X-Session-Id") for headers, _ in server.requests}
        assert_true(len(sessions) == 1 and None not in sessions, sessions)


def test_escape_during_a_web_search_stops_the_turn(root, home, *, binary):
    finished = threading.Event()

    def hang(handler, _):
        finished.wait(budget(10))
        try:
            write_json_response(handler, {"error": {"message": "released"}}, status=500)
        except (BrokenPipeError, ConnectionResetError):
            pass

    with Server([hang]) as search_server:
        with Server(
            [tool_call("web_search", {"queries": ["slow"]}), event({"content": "kept going"})]
        ) as model_server:
            env = search_env(home, model_server, search_server)
            try:
                status, output = run_pty(
                    root,
                    env,
                    [
                        (b"search\n", b"Searching the web"),
                        (b"\x1b", b"\xc2\xb7 interrupted"),
                        b"/q\n",
                    ],
                    args=("--yolo",),
                    timeout=20,
                    binary=binary,
                )
            finally:
                finished.set()
            assert_true(status == 0, output)
            assert_true(b"kept going" not in output, output)
            assert_true(len(model_server.requests) == 1, model_server.requests)


def test_web_search_is_a_tool_call_on_either_route(root, home, *, binary):
    """A search reads as one call and its answer stays in the conversation, so
    the next request still has a record of it."""

    def responses_call(handler, body):
        assert_true(all(tool.get("type") == "function" for tool in body["tools"]), body["tools"])
        arguments = json.dumps({"queries": ["C++20"]})
        write_sse_sequence(
            handler,
            [
                {
                    "type": "response.output_item.done",
                    "output_index": 0,
                    "item": {
                        "type": "function_call",
                        "call_id": "call-1",
                        "name": "web_search",
                        "arguments": arguments,
                    },
                },
                {
                    "type": "response.completed",
                    "response": {"status": "completed", "usage": {"input_tokens": 1}},
                },
            ],
        )

    def responses_finish(handler, body):
        output = next(i for i in body["input"] if i.get("type") == "function_call_output")
        assert_true("responses-search-ok" in output["output"], output)
        assert_true("web_search_call" not in json.dumps(body["input"]), body["input"])
        write_sse_sequence(
            handler,
            [
                {"type": "response.output_text.delta", "delta": "finished"},
                {
                    "type": "response.completed",
                    "response": {"status": "completed", "usage": {"input_tokens": 1}},
                },
            ],
        )

    def anthropic_call(handler, body):
        assert_true(all("input_schema" in tool for tool in body["tools"]), body["tools"])
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 1}}},
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {
                        "type": "tool_use",
                        "id": "call-1",
                        "name": "web_search",
                        "input": {},
                    },
                },
                {
                    "type": "content_block_delta",
                    "index": 0,
                    "delta": {
                        "type": "input_json_delta",
                        "partial_json": json.dumps({"queries": ["C++20"]}),
                    },
                },
                {"type": "content_block_stop", "index": 0},
                {
                    "type": "message_delta",
                    "delta": {"stop_reason": "tool_use"},
                    "usage": {"output_tokens": 1},
                },
                {"type": "message_stop"},
            ],
        )

    def anthropic_finish(handler, body):
        assert_true("anthropic-search-ok" in json.dumps(body["messages"][-1]), body["messages"])
        assert_true("server_tool_use" not in json.dumps(body["messages"]), body["messages"])
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 1}}},
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {"type": "text", "text": "finished"},
                },
                {"type": "content_block_stop", "index": 0},
                {
                    "type": "message_delta",
                    "delta": {"stop_reason": "end_turn"},
                    "usage": {"output_tokens": 1},
                },
                {"type": "message_stop"},
            ],
        )

    def responses_stream(handler, body):
        assert_true(body["tools"] == [{"type": "web_search"}], body["tools"])
        write_sse_sequence(
            handler,
            [
                {
                    "type": "response.output_item.added",
                    "output_index": 0,
                    "item": {
                        "type": "web_search_call",
                        "id": "ws_1",
                        "status": "in_progress",
                    },
                },
                {
                    "type": "response.web_search_call.searching",
                    "output_index": 0,
                    "item_id": "ws_1",
                },
                {
                    "type": "response.web_search_call.completed",
                    "output_index": 0,
                    "item_id": "ws_1",
                },
                # Responses names the same finished search twice; a client
                # must see one completion, and usage must count one search.
                {
                    "type": "response.output_item.done",
                    "output_index": 0,
                    "item": {
                        "type": "web_search_call",
                        "id": "ws_1",
                        "status": "completed",
                    },
                },
                {"type": "response.output_text.delta", "delta": "responses-search-ok"},
                {
                    "type": "response.completed",
                    "response": {
                        "status": "completed",
                        "usage": {"input_tokens": 6, "output_tokens": 2},
                    },
                },
            ],
        )

    def anthropic_stream(handler, body):
        assert_true(
            body["tools"] == [{"type": "web_search_20250305", "name": "web_search", "max_uses": 3}],
            body["tools"],
        )
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 5}}},
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {
                        "type": "server_tool_use",
                        "id": "srvtoolu_1",
                        "name": "web_search",
                        "input": {"query": "C++20"},
                    },
                },
                {"type": "content_block_stop", "index": 0},
                {
                    "type": "content_block_start",
                    "index": 1,
                    "content_block": {
                        "type": "web_search_tool_result",
                        "tool_use_id": "srvtoolu_1",
                        "content": [
                            {
                                "type": "web_search_result",
                                "url": "https://example.com/anthropic",
                            }
                        ],
                    },
                },
                {"type": "content_block_stop", "index": 1},
                {
                    "type": "content_block_start",
                    "index": 2,
                    "content_block": {"type": "text", "text": ""},
                },
                {
                    "type": "content_block_delta",
                    "index": 2,
                    "delta": {"type": "text_delta", "text": "anthropic-search-ok"},
                },
                {"type": "content_block_stop", "index": 2},
                {
                    "type": "message_delta",
                    "delta": {"stop_reason": "end_turn"},
                    "usage": {"output_tokens": 3},
                },
                {"type": "message_stop"},
            ],
        )

    for wire_api, handlers in (
        ("responses", [responses_call, responses_stream, responses_finish]),
        ("anthropic_messages", [anthropic_call, anthropic_stream, anthropic_finish]),
    ):
        with Server(handlers) as server:
            env = base_env(home, server.url)
            env.update(
                {
                    "UAGENT_PROVIDERS": test_providers(
                        server.url,
                        api_key="search-key",
                        wire_api=wire_api,
                        supports=["hosted_search"],
                    ),
                    "UAGENT_WEB_SEARCH_BACKEND": "auto",
                }
            )
            result = run(root, env, "--yolo", "--json-stream", "-p", "search", binary=binary)
            assert_true(result.returncode == 0, result.stderr)
            records = [json.loads(line) for line in result.stdout.splitlines()]
            assert_true(len(server.requests) == 3, (wire_api, len(server.requests)))
        calls = [r for r in records if r["type"] == "tool.call"]
        assert_true([r["data"]["name"] for r in calls] == ["web_search"], (wire_api, calls))
        # The side request stays out of what the conversation shows.
        assert_true(not [r for r in records if r["type"] == "response.hosted_tool"], records)
        usage = next(r for r in records if r["type"] == "usage")
        assert_true(usage["data"]["usage"]["web_searches"] == 1, usage)


def test_provider_anthropic_hosted_tool_pause_turn_replay(root, home, *, binary):
    code = {"type": "code_execution_20250825", "name": "code_execution"}

    def first(handler, body):
        assert_true(handler.path == "/v1/messages", handler.path)
        assert_true(handler.headers.get("x-api-key") == "anthropic-key", handler.headers)
        assert_true(handler.headers.get("anthropic-version") == "2023-06-01", handler.headers)
        assert_true(handler.headers.get("Authorization") is None, handler.headers)
        assert_true(body["tools"][-1] == code, body["tools"])
        assert_true("system" in body and body["messages"][0]["role"] == "user", body)
        assert_true(body["system"][0]["cache_control"] == {"type": "ephemeral"}, body)
        assert_true(body["cache_control"] == {"type": "ephemeral"}, body)
        write_sse_sequence(
            handler,
            [
                {
                    "type": "message_start",
                    "message": {"usage": {"input_tokens": 5}},
                },
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {
                        "type": "server_tool_use",
                        "id": "search-1",
                        "name": "code_execution",
                        "input": {"code": "6*7"},
                    },
                },
                {"type": "content_block_stop", "index": 0},
                {
                    "type": "content_block_start",
                    "index": 1,
                    "content_block": {
                        "type": "code_execution_tool_result",
                        "tool_use_id": "search-1",
                        "content": {"type": "code_execution_result", "stdout": "42"},
                    },
                },
                {"type": "content_block_stop", "index": 1},
                {
                    "type": "message_delta",
                    "delta": {"stop_reason": "pause_turn"},
                    "usage": {"output_tokens": 2},
                },
                {"type": "message_stop"},
            ],
        )

    def second(handler, body):
        assistant = body["messages"][-1]
        assert_true(assistant["role"] == "assistant", body["messages"])
        types = [block.get("type") for block in assistant["content"]]
        assert_true(types == ["server_tool_use", "code_execution_tool_result"], assistant)
        assert_true(assistant["content"][1]["content"]["stdout"] == "42", assistant)
        write_sse_sequence(
            handler,
            [
                {
                    "type": "message_start",
                    "message": {"usage": {"input_tokens": 9}},
                },
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {"type": "text", "text": ""},
                },
                {
                    "type": "content_block_delta",
                    "index": 0,
                    "delta": {"type": "text_delta", "text": "anthropic-native-ok"},
                },
                {
                    "type": "content_block_delta",
                    "index": 0,
                    "delta": {
                        "type": "citations_delta",
                        "citation": {
                            "type": "web_search_result_location",
                            "url": "https://example.com/anthropic",
                            "title": "Anthropic source",
                            "cited_text": "source text",
                        },
                    },
                },
                {"type": "content_block_stop", "index": 0},
                {
                    "type": "message_delta",
                    "delta": {"stop_reason": "end_turn"},
                    "usage": {"output_tokens": 3},
                },
                {"type": "message_stop"},
            ],
        )

    with Server([first, second]) as server:
        env = base_env(home, server.url)
        env.update(
            {
                "UAGENT_MODEL": "box/claude-test",
                "UAGENT_PROVIDERS": json.dumps(
                    {
                        "box": {
                            "base_url": server.url,
                            "api_key": "anthropic-key",
                            "wire_api": "anthropic_messages",
                            "hosted_tools": [code],
                        }
                    }
                ),
            }
        )
        result = run(root, env, "--yolo", "--json", "-p", "compute", binary=binary)
        envelope = json.loads(result.stdout)
        assert_true(result.returncode == 0, (result.stderr, envelope))
        assert_true(envelope["answer"].startswith("anthropic-native-ok"), envelope)
        assert_true(len(server.requests) == 2, server.requests)
        sessions = {headers.get("X-Session-Id") for headers, _ in server.requests}
        assert_true(len(sessions) == 1 and None not in sessions, sessions)


def test_provider_defined_hosted_tool_is_sent_and_replayed(root, home, *, binary):
    """A tool defined in hosted_tools is sent as written and its blocks replayed."""
    code = {"type": "code_execution_20250825", "name": "code_execution"}

    def first(handler, body):
        assert_true(body["tools"][-1] == code, body["tools"])
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 5}}},
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {
                        "type": "server_tool_use",
                        "id": "srvtoolu_1",
                        "name": "code_execution",
                        "input": {},
                    },
                },
                {
                    "type": "content_block_delta",
                    "index": 0,
                    "delta": {"type": "input_json_delta", "partial_json": '{"code":"6*7"}'},
                },
                {"type": "content_block_stop", "index": 0},
                {
                    "type": "content_block_start",
                    "index": 1,
                    "content_block": {
                        "type": "code_execution_tool_result",
                        "tool_use_id": "srvtoolu_1",
                        "content": {"type": "code_execution_result", "stdout": "42"},
                    },
                },
                {"type": "content_block_stop", "index": 1},
                {
                    "type": "content_block_start",
                    "index": 2,
                    "content_block": {"type": "text", "text": "forty-two"},
                },
                {"type": "content_block_stop", "index": 2},
                {
                    "type": "message_delta",
                    "delta": {"stop_reason": "end_turn"},
                    "usage": {"output_tokens": 3},
                },
                {"type": "message_stop"},
            ],
        )

    def second(handler, body):
        assistant = body["messages"][-2]
        types = [block.get("type") for block in assistant["content"]]
        assert_true(types == ["server_tool_use", "code_execution_tool_result", "text"], assistant)
        assert_true(assistant["content"][0]["input"] == {"code": "6*7"}, assistant)
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 9}}},
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {"type": "text", "text": "replayed"},
                },
                {"type": "content_block_stop", "index": 0},
                {"type": "message_delta", "delta": {"stop_reason": "end_turn"}},
                {"type": "message_stop"},
            ],
        )

    with Server([first, second]) as server:
        env = base_env(home, server.url)
        env.update(
            {
                "UAGENT_MODEL": "box/claude-test",
                "UAGENT_PROVIDERS": json.dumps(
                    {
                        "box": {
                            "base_url": server.url,
                            "api_key": "box-key",
                            "wire_api": "anthropic_messages",
                            "hosted_tools": [code],
                        }
                    }
                ),
            }
        )
        # Two turns of one conversation: the second resends what the first ran.
        result = run_dialog(root, env, "compute\nand?\n/q\n", "--yolo", binary=binary)
        assert_true(result.returncode == 0, (result.stdout, result.stderr))
        assert_true("forty-two" in result.stdout, result.stdout)
        assert_true("replayed" in result.stdout, result.stdout)
        assert_true(len(server.requests) == 2, len(server.requests))


def test_anthropic_reply_cut_inside_a_call_continues(root, home, *, binary):
    """The catalogue's limit is the cap; a cut call is dropped and the turn goes on."""

    def call(index, call_id, arguments):
        return [
            {
                "type": "content_block_start",
                "index": index,
                "content_block": {
                    "type": "tool_use",
                    "id": call_id,
                    "name": "read_path",
                    "input": {},
                },
            },
            {
                "type": "content_block_delta",
                "index": index,
                "delta": {"type": "input_json_delta", "partial_json": arguments},
            },
            {"type": "content_block_stop", "index": index},
        ]

    def cut(handler, body):
        assert_true(body["max_tokens"] == 64000, body["max_tokens"])
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 5}}},
                *call(0, "whole", '{"path":"."}'),
                *call(1, "cut", '{"path":'),
                {"type": "message_delta", "delta": {"stop_reason": "max_tokens"}},
                {"type": "message_stop"},
            ],
        )

    def rest(handler, body):
        assistant, results = body["messages"][-2:]
        calls = [block["id"] for block in assistant["content"] if block["type"] == "tool_use"]
        assert_true(calls == ["whole"], assistant)
        answered = [
            block["tool_use_id"] for block in results["content"] if block["type"] == "tool_result"
        ]
        assert_true(answered == ["whole"], results)
        assert_true("partial model response: max_tokens" in json.dumps(results), results)
        write_sse_sequence(
            handler,
            [
                {"type": "message_start", "message": {"usage": {"input_tokens": 9}}},
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {"type": "text", "text": "cut-continued"},
                },
                {"type": "content_block_stop", "index": 0},
                {"type": "message_delta", "delta": {"stop_reason": "end_turn"}},
                {"type": "message_stop"},
            ],
        )

    catalog = {"data": [{"id": "claude-test", "max_input_tokens": 200000, "max_tokens": 64000}]}
    with Server([cut, rest], get_response=catalog) as server:
        env = base_env(home, server.url)
        env.update(
            {
                "UAGENT_MODEL": "box/claude-test",
                "UAGENT_PROVIDERS": json.dumps(
                    {
                        "box": {
                            "base_url": server.url,
                            "api_key": "box-key",
                            "wire_api": "anthropic_messages",
                        }
                    }
                ),
            }
        )
        result = run(root, env, "--yolo", "-p", "inspect", binary=binary)
        assert_true(result.returncode == 0, (result.stdout, result.stderr))
        assert_true(result.stdout.strip() == "cut-continued", result.stdout)
        assert_true(len(server.requests) == 2, len(server.requests))


def test_uagent_tool_reports_live_configuration(root, home, *, binary):
    """uagent inspection answers from the running binary and never leaks secrets."""
    save_settings(home, binary=binary, UAGENT_MAX_TOOL_CALLS=120)

    def ask_config(_, body):
        assert_true("uagent" in function_names(body), function_names(body))
        return uagent_show("config", name="UAGENT_MAX_TOOL_CALLS")

    def ask_status(_, body):
        described = json.loads(tool_results(body["messages"])[-1])
        setting = described["settings"][0]
        assert_true(setting["name"] == "UAGENT_MAX_TOOL_CALLS", setting)
        assert_true(setting["effective"] == 120, setting)
        assert_true(setting["source"] == "user", setting)
        assert_true(setting["default"] == 0, setting)
        assert_true(setting["takes_effect"] == "next-user-turn", setting)
        return uagent_show("status", "call-2")

    def ask_prompt(_, body):
        status = json.loads(tool_results(body["messages"])[-1])
        assert_true(status["version"], status)
        assert_true(status["approval"] == "yolo", status)
        return uagent_show("routes", "call-3")

    def ask_routes(_, body):
        # A model that cannot read the route table guesses a selection, and a
        # wrong guess fails as an auth error, not as the typo it is.
        described = json.loads(tool_results(body["messages"])[-1])
        named = {route["name"]: route for route in described["models"]}
        route = named.get("fixture-provider/fixture-route")
        assert_true(route is not None, described)
        assert_true(route["model"] == "fixture-model", described)
        assert_true(route["credential"] == "set", described)
        scoped = {provider["name"] for provider in described["providers"]}
        assert_true("fixture-provider" in scoped, described)
        assert_true(described["selection"] == "provider/model[:effort]", described)
        assert_true("high" in described["efforts"], described)
        # The table names routes; it never carries what authenticates them.
        assert_true("canary-route-key" not in json.dumps(described), described)
        return uagent_show("prompt", "call-4")

    def finish(_, body):
        described = json.loads(tool_results(body["messages"])[-1])
        prompt = body["messages"][0]["content"]
        assert_true(described["effective"] == prompt, described)
        assert_true(described["bytes"] == len(prompt.encode()), described)
        sources = {source["scope"]: source for source in described["sources"]}
        assert_true(sources["built-in"]["active"], sources)
        # Instructions ride in the repository context; no prompt documents.
        assert_true(set(sources) <= {"built-in", "repository"}, sources)
        serialized = json.dumps(body["messages"])
        assert_true("canary-api-key" not in serialized, "secret leaked into transcript")
        return event({"content": "self-info-ok"})

    with Server(
        [open_config_skill, ask_config, ask_status, ask_prompt, ask_routes, finish]
    ) as server:
        env = config_skill_env(base_env(home, server.url))
        env.update(
            {
                "UAGENT_PROVIDERS": json.dumps(
                    {
                        "test": {"base_url": server.url, "api_key": "canary-api-key"},
                        "fixture-provider": {
                            "base_url": server.url,
                            "api_key": "canary-route-key",
                            "models": {"fixture-route": "fixture-model"},
                        },
                    }
                ),
            }
        )
        result = run(root, env, "--yolo", "-p", "describe yourself", binary=binary)
        assert_true(result.returncode == 0, result.stderr)
        assert_true(result.stdout.strip().endswith("self-info-ok"), result.stdout)
        assert_true("canary-route-key" not in result.stdout, result.stdout)


def test_uagent_tool_lists_every_setting(root, home, *, binary):
    """Inspecting config without a name returns the whole catalogue, uncut."""
    save_settings(home, binary=binary, UAGENT_MAX_TOOL_CALLS=120)

    def ask(_, _body):
        return uagent_show("config")

    def finish(_, body):
        result = tool_results(body["messages"])[-1]
        # Longer than the usual tool-result cap, and still one JSON document.
        assert_true(len(result) > 8000, len(result))
        named = {setting["name"]: setting for setting in json.loads(result)["settings"]}
        setting = named["UAGENT_MAX_TOOL_CALLS"]
        assert_true(setting["key"] == "limits.maxToolCalls", setting)
        assert_true(setting["effective"] == 120 and setting["default"] == 0, setting)
        assert_true(setting["description"], setting)
        # The providers are named, as a question about them needs, keys hidden.
        assert_true(named["UAGENT_PROVIDERS"]["effective"]["test"]["base_url"], named)
        assert_true("canary-api-key" not in result, "secret leaked into catalogue")
        return event({"content": "catalogue-ok"})

    with Server([open_config_skill, ask, finish]) as server:
        env = config_skill_env(base_env(home, server.url))
        env["UAGENT_PROVIDERS"] = test_providers(server.url, api_key="canary-api-key")
        # Room for the whole catalogue beside the tools, so it is read uncut
        # rather than compacted away.
        env["UAGENT_CONTEXT"] = "32768"
        result = run(root, env, "--yolo", "-p", "list settings", binary=binary)
        assert_true(result.returncode == 0, result.stderr)
        assert_true(result.stdout.strip().endswith("catalogue-ok"), result.stdout)


def test_effort_is_part_of_the_conversations_model_choice(root, home, *, binary):
    """/effort changes the model the conversation chose, at the same scope."""
    with Server([event({"content": "ready"})]) as server:
        env = base_env(home, server.url)
        session = run_dialog(
            root, env, "/effort high\n/config\n/effort default\n/config\n/quit\n", binary=binary
        )
        assert_true(session.returncode == 0, session.stderr)
        chosen = [line for line in session.stdout.splitlines() if "UAGENT_MODEL = " in line]
        assert_true(
            len(chosen) == 2
            and chosen[0].split(" · ")[0].endswith(":high")
            and not chosen[1].split(" · ")[0].endswith(":high")
            and all("conversation" in line for line in chosen),
            session.stdout,
        )
        assert_true(not saved_settings(home), "effort left the conversation")


def test_provider_summary_capability_fallback(root, home, *, binary):
    def reject(handler, body):
        assert_true(body["reasoning"]["summary"] == "auto", body)
        write_json_response(
            handler, {"error": {"message": "Unsupported parameter: reasoning.summary"}}, status=400
        )

    def answer(handler, body):
        assert_true("summary" not in body.get("reasoning", {}), body)
        write_sse_sequence(
            handler,
            [
                {"type": "response.output_text.delta", "delta": "summary-fallback-ok"},
                {"type": "response.completed", "response": {"status": "completed"}},
            ],
        )

    with Server([reject, answer]) as server:
        env = base_env(home, server.url)
        env.update(
            {
                "UAGENT_PROVIDERS": test_providers(
                    server.url, wire_api="responses", features={"reasoning_summary": True}
                ),
            }
        )
        result = run(root, env, "-p", "inspect", binary=binary)
        assert_true(result.returncode == 0, result.stderr)
        assert_true("summary-fallback-ok" in result.stdout, result.stdout)
        assert_true(len(server.requests) == 2, len(server.requests))


def catalog_of(context):
    return {"data": [{"id": "catalog-model", "context_length": context}]}


def window_of(result):
    return next(line for line in result.stdout.splitlines() if line.strip().startswith("context"))


def test_a_start_reuses_the_days_catalogue_instead_of_waiting_for_it(root, home, *, binary):
    delay = 4
    catalog = catalog_of(40000)

    fetched = []

    def slow_catalog(_):
        # Only the cold start needs a provider slower than the prompt.
        if not fetched:
            time.sleep(delay)
        fetched.append(True)
        return catalog

    with Server([event({"content": "catalog-ok"})] * 3, get_response=slow_catalog) as server:
        env = {**base_env(home, server.url), "UAGENT_MODEL": "test/catalog-model"}
        del env["UAGENT_CONTEXT"]
        # The first start has no catalogue: it waits for the provider's.
        cold = run_dialog(root, env, "/status\n/q\n", timeout=3 * delay, binary=binary)
        assert_true(cold.returncode == 0, cold.stderr)
        assert_true("40k" in window_of(cold), cold.stdout)
        assert_true(len(server.get_requests) == 1, server.get_requests)

        # The next shows its prompt long before the provider would answer, and
        # runs on the model and window it learned.
        started = time.monotonic()
        prompt_at = []
        code, output = run_pty(
            root,
            env,
            [(b"probe\n", b"catalog-ok"), b"/q\n"],
            before_payload=lambda: prompt_at.append(time.monotonic() - started),
            binary=binary,
        )
        assert_true(code == 0, output[-2000:])
        assert_true(prompt_at[0] < delay - 1, prompt_at)
        assert_true(len(server.get_requests) == 1, server.get_requests)
        assert_true(server.requests[-1][1]["model"] == "catalog-model", server.requests[-1])
        warm = run_dialog(root, env, "/status\n/q\n", timeout=3 * delay, binary=binary)
        assert_true("40k" in window_of(warm), warm.stdout)

        # A fresh query of the catalogue, the picker's, keeps the copy current.
        catalog.update(catalog_of(80000))
        requests = len(server.get_requests)
        listed = run_dialog(root, env, "/model catalog\n/q\n", timeout=3 * delay, binary=binary)
        assert_true(listed.returncode == 0, listed.stderr)
        assert_true(len(server.get_requests) == requests + 1, server.get_requests)
        refreshed = run_dialog(root, env, "/status\n/q\n", timeout=3 * delay, binary=binary)
        assert_true("80k" in window_of(refreshed), refreshed.stdout)

        # A catalogue a day old is asked for again.
        requests = len(server.get_requests)
        for cached in (home / ".uagent" / "models").iterdir():
            old = time.time() - 25 * 3600
            os.utime(cached, (old, old))
        catalog.update(catalog_of(90000))
        stale = run_dialog(root, env, "/status\n/q\n", timeout=3 * delay, binary=binary)
        assert_true(len(server.get_requests) == requests + 1, server.get_requests)
        assert_true("90k" in window_of(stale), stale.stdout)

        # A model the kept catalogue does not list yet is looked up.
        requests = len(server.get_requests)
        catalog["data"].append({"id": "newer-model", "context_length": 16000})
        newer = run_dialog(
            root, {**env, "UAGENT_MODEL": "test/newer-model"}, "/status\n/q\n", binary=binary
        )
        assert_true(len(server.get_requests) == requests + 1, server.get_requests)
        assert_true("16k" in window_of(newer), newer.stdout)


def test_only_a_usable_catalogue_is_kept_and_read(root, home, *, binary):
    answers = [
        # An HTTP failure whose body looks like a catalogue.
        (500, catalog_of(11000)),
        (200, {"data": []}),
        (200, catalog_of(40000)),
        (200, catalog_of(50000)),
    ]

    def answer(handler):
        status, body = answers.pop(0)
        write_json_response(handler, body, status=status)

    with Server([event({"content": "catalog-ok"})], get_response=answer) as server:
        env = {**base_env(home, server.url), "UAGENT_MODEL": "test/catalog-model"}
        del env["UAGENT_CONTEXT"]
        models = home / ".uagent" / "models"

        for _ in range(2):
            run_dialog(root, env, "/q\n", binary=binary)
            assert_true(not list(models.glob("*")), list(models.glob("*")))

        started = run_dialog(root, env, "/status\n/q\n", binary=binary)
        assert_true("40k" in window_of(started), started.stdout)
        [cached] = models.glob("*")

        # A kept answer that holds no model is not read.
        kept = json.loads(cached.read_text())
        kept["response"] = {"data": [{}]}
        cached.write_text(json.dumps(kept))
        again = run_dialog(root, env, "/status\n/q\n", binary=binary)
        assert_true("50k" in window_of(again), again.stdout)
        assert_true(len(server.get_requests) == 4, server.get_requests)


def test_no_model_set_headless_names_the_providers(root, home, *, binary):
    models = {"data": [{"id": f"model-{number:02d}"} for number in range(12)]}
    with Server([event({"content": "never asked"})], get_response=models) as server:
        env = base_env(home, server.url)
        del env["UAGENT_MODEL"]
        for flags in (("-p", "probe"), ("--json", "-p", "probe")):
            result = run(root, env, *flags, binary=binary)
            text = result.stdout + result.stderr
            assert_true(result.returncode != 0, text)
            assert_true("no model set: set `model` as provider/model" in text, text)
            assert_true("one of: test" in text, text)
        assert_true(not server.requests, server.requests)


def test_a_conversation_without_a_model_starts_at_the_picker(root, home, *, binary):
    models = {"data": [{"id": "alpha"}, {"id": "beta"}]}
    with Server(
        [event({"content": "beta-answered"}), event({"content": "again"})], get_response=models
    ) as server:
        env = base_env(home, server.url)
        del env["UAGENT_MODEL"]
        # Said in words when a message is sent before choosing.
        skipped = run_dialog(root, env, "\x1b\nprobe\n/q\n", binary=binary)
        output = skipped.stdout + skipped.stderr
        assert_true("no model set: choose one with /model" in output, output)
        assert_true(not server.requests, server.requests)
        assert_true(not saved_settings(home), "nothing was chosen")

        result = run_dialog(root, env, "2\nprobe\n/q\n", binary=binary)
        assert_true(result.returncode == 0, result.stderr)
        assert_true("beta-answered" in result.stdout, result.stdout)
        assert_true(server.requests[0][1]["model"] == "beta", server.requests)
        # The first choice is kept for the conversations after it.
        assert_true(saved_settings(home) == {"model": "test/beta"}, saved_settings(home))
        later = run_dialog(root, env, "probe\n/q\n", binary=binary)
        assert_true("again" in later.stdout, later.stdout + later.stderr)
        assert_true(server.requests[1][1]["model"] == "beta", server.requests)


def test_images_go_to_a_vision_model_of_the_same_endpoint(root, home, *, binary):
    picture = root / "shot.png"
    picture.write_bytes(SMALL_PNG)
    models = {
        "data": [
            {"id": "text-model", "input_modalities": ["text"]},
            {"id": "vision-model", "input_modalities": ["text", "image"]},
        ]
    }

    def describe(_, body):
        assert_true(body.get("model") == "vision-model", body.get("model"))
        return event({"content": "a terminal showing a stack trace"})

    def answer(_, body):
        assert_true(body.get("model") == "text-model", body.get("model"))
        assert_true("stack trace" in json.dumps(body["messages"]), body["messages"])
        return event({"content": "saw-it"})

    with Server([describe, answer], get_response=models) as server:
        env = base_env(home, server.url)
        env["UAGENT_MODEL"] = "test/text-model"
        del env["UAGENT_CONTEXT"]
        result = run(
            root, env, "--yolo", "--attach", str(picture), "-p", "what is this", binary=binary
        )
        assert_true(result.returncode == 0, result.stderr)
        assert_true(result.stdout.strip() == "saw-it", result.stdout)

    # No model of the endpoint accepts images: the person is told what to set.
    text_only = {"data": [{"id": "text-model", "input_modalities": ["text"]}]}
    with Server([event({"content": "blind"})], get_response=text_only) as server:
        env = base_env(home, server.url)
        env["UAGENT_MODEL"] = "test/text-model"
        del env["UAGENT_CONTEXT"]
        result = run(
            root,
            env,
            "--yolo",
            "--attach",
            str(picture),
            "--json-stream",
            "-p",
            "what",
            binary=binary,
        )
        assert_true(
            "no model on this endpoint accepts images; set image.model" in result.stdout,
            result.stdout + result.stderr,
        )
        assert_true(len(server.requests) == 1, server.requests)


def test_free_provider_filters_live_and_cached_image_fallback(root, home, *, binary):
    picture = root / "shot.png"
    picture.write_bytes(SMALL_PNG)
    metadata = {
        "context_length": 65536,
        "supported_parameters": ["tools"],
        "pricing": {"prompt": "0", "completion": "0"},
    }
    models = {
        "data": [
            {"id": "paid-vision", "input_modalities": ["text", "image"]},
            {**metadata, "id": "text:free", "input_modalities": ["text"]},
            {**metadata, "id": "vision:free", "input_modalities": ["text", "image"]},
        ]
    }

    def reply(_, body):
        assert_true(body["model"] in ("text:free", "vision:free"), body)
        assert_true(
            body.get("provider", {}).get("max_price")
            == {"prompt": 0, "completion": 0, "request": 0, "image": 0},
            body,
        )
        assert_true("plugins" not in body, body)
        return event({"content": "free-ok"})

    with Server([reply] * 4, get_response=models) as server:
        provider = {
            "base_url": server.url,
            "api_key": "test-key",
            "supports": OPENROUTER_SUPPORTS,
            "options": {"free_only": True},
        }
        env = provider_env(home, server.url, {"free": provider}, "free/text:free")
        del env["UAGENT_CONTEXT"]
        for _ in range(2):  # The second run uses the same cached catalogue.
            result = run(
                root, env, "--yolo", "--attach", str(picture), "-p", "describe", binary=binary
            )
            assert_true(result.returncode == 0, result.stderr)
            assert_true(result.stdout.strip() == "free-ok", result.stdout)
        assert_true(
            [body["model"] for _, body in server.requests] == ["vision:free", "text:free"] * 2,
            server.requests,
        )
        assert_true(len(server.get_requests) == 1, server.get_requests)


def test_openrouter_sign_in_saves_a_free_key_from_the_terminal_and_the_web(root, home, *, binary):
    metadata = {
        "context_length": 65536,
        "supported_parameters": ["tools"],
        "pricing": {"prompt": "0", "completion": "0"},
    }
    models = {"data": [{"id": "paid"}, {**metadata, "id": "coder:free"}]}
    codes = {}

    def redeem(handler, body):
        # Only the verifier the challenge was made from redeems the code.
        digest = hashlib.sha256(body["code_verifier"].encode()).digest()
        challenge = base64.urlsafe_b64encode(digest).rstrip(b"=").decode()
        known = codes.get(body["code"]) == challenge
        write_json_response(
            handler,
            {"key": "sk-or-signed-in"} if known else {"error": {"message": "bad code"}},
            status=200 if known else 403,
        )

    def challenge_of(text):
        return text.split("code_challenge=")[1].split("&")[0]

    with Server([redeem], get_response=models) as server:
        env = base_env(home, server.url)
        del env["UAGENT_PROVIDERS"], env["UAGENT_MODEL"]
        save_settings(
            home, binary=binary, UAGENT_PROVIDERS={"openrouter-free": {"base_url": server.url}}
        )

        def control(**request):
            result = run(
                root, env, "--control", json.dumps({"kind": "openrouter", **request}), binary=binary
            )
            return json.loads(result.stdout)

        # The web: the host keeps the verifier between the two steps.
        started = control(action="start", callback="http://localhost:8080/")
        assert_true("callback_url=http%3A%2F%2Flocalhost%3A8080%2F" in started["url"], started)
        codes["web"] = challenge_of(started["url"])
        refused = control(action="finish", code="web", state="another")
        assert_true("no longer open" in refused["error"], refused)
        assert_true(not server.requests, server.requests)
        started = control(action="start", callback="http://localhost:8080/")
        codes["web"] = challenge_of(started["url"])
        state = started["url"].split("state=")[1].split("&")[0]
        done = control(action="finish", code="web", state=state)
        assert_true(done == {"model": "openrouter-free/coder:free"}, done)
        saved = saved_settings(home)
        assert_true(saved["variables"]["OPENROUTER_FREE_API_KEY"] == "sk-or-signed-in", saved)
        assert_true("sk-or" not in json.dumps(done), done)
        again = control(action="finish", code="web")
        assert_true("no longer open" in again["error"], again)

        # The terminal without a browser: a link, then the code it shows.
        result = subprocess.run(
            [str(binary), "setup", "openrouter", "--no-browser"],
            cwd=root,
            env=env,
            input="typed\n",
            text=True,
            capture_output=True,
            timeout=budget(10),
        )
        assert_true(result.returncode == 1 and "did not accept" in result.stderr, result)

    def late(handler, body):
        codes["typed"] = hashlib.sha256(body["code_verifier"].encode()).hexdigest()
        write_json_response(handler, {"key": "sk-or-typed"})

    with Server([late], get_response=models) as server:
        save_settings(
            home, binary=binary, UAGENT_PROVIDERS={"openrouter-free": {"base_url": server.url}}
        )
        result = subprocess.run(
            [str(binary), "setup", "openrouter", "--no-browser"],
            cwd=root,
            env=env,
            input="typed\n",
            text=True,
            capture_output=True,
            timeout=budget(10),
        )
        assert_true(result.returncode == 0, result.stdout + result.stderr)
        digest = bytes.fromhex(codes["typed"])
        shown = base64.urlsafe_b64encode(digest).rstrip(b"=").decode()
        assert_true(f"{server.url}/auth?code_challenge={shown}" in result.stdout, result.stdout)
        assert_true("callback_url" not in result.stdout, result.stdout)
        assert_true("new conversations use openrouter-free/coder:free" in result.stdout, result)
        saved = saved_settings(home)
        assert_true(saved["variables"]["OPENROUTER_FREE_API_KEY"] == "sk-or-typed", saved)


def test_an_image_the_vision_model_cannot_read_is_tried_once_per_turn(root, home, *, binary):
    picture = root / "shot.png"
    picture.write_bytes(SMALL_PNG)
    models = {
        "data": [
            {"id": "text-model", "input_modalities": ["text"]},
            {"id": "vision-model", "input_modalities": ["text", "image"]},
        ]
    }
    answers = iter([tool_call("run", {"command": "true"}), event({"content": "done"})])

    def respond(handler, body):
        if body.get("model") == "vision-model":
            write_json_response(handler, {"error": {"message": "Could not process image"}}, 400)
            return None
        assert_true("[Image analysis failed" in json.dumps(body["messages"]), body["messages"])
        return next(answers)

    with Server([respond], get_response=models) as server:
        env = base_env(home, server.url)
        env["UAGENT_MODEL"] = "test/text-model"
        del env["UAGENT_CONTEXT"]
        result = run(root, env, "--yolo", "--attach", str(picture), "-p", "what", binary=binary)
        assert_true(result.stdout.strip() == "done", result.stdout + result.stderr)
        # Two steps of one turn, one attempt at the image: the failure is
        # remembered rather than paid again before every step.
        vision = [body for _, body in server.requests if body.get("model") == "vision-model"]
        assert_true(len(vision) == 1, [body.get("model") for _, body in server.requests])


def test_search_goes_to_an_endpoint_that_offers_it_and_otherwise_is_off(root, home, *, binary):
    def searched(_, body):
        assert_true(body["model"] == "search-model", body)
        return {"choices": [{"message": {"content": "found it"}, "finish_reason": "stop"}]}

    with Server([searched]) as search_server:
        providers = {
            "search": {
                "base_url": search_server.url,
                "api_key": "search-key",
                "supports": OPENROUTER_SUPPORTS,
            }
        }
        with Server(
            [tool_call("web_search", {"queries": ["current fact"]}), event({"content": "done"})]
        ) as plain:
            env = base_env(home, plain.url)
            env["UAGENT_PROVIDERS"] = json.dumps({"test": {"base_url": plain.url}, **providers})
            env["UAGENT_WEB_SEARCH_MODEL"] = "search-model"
            result = run(root, env, "--yolo", "-p", "search", binary=binary)
            assert_true(result.stdout.strip() == "done", result.stdout + result.stderr)
            assert_true("web_search" in function_names(plain.requests[0][1]), plain.requests)
            assert_true(len(search_server.requests) == 1, search_server.requests)

        # The endpoint's model names are not the conversation's to lend: with
        # none named for search, the tool is not offered and the person is told.
        with Server([event({"content": "first"}), event({"content": "second"})]) as plain:
            env = base_env(home, plain.url)
            env["UAGENT_PROVIDERS"] = json.dumps({"test": {"base_url": plain.url}, **providers})
            result = run_dialog(root, env, "one\ntwo\n/q\n", "--yolo", binary=binary)
            assert_true(result.returncode == 0, result.stdout + result.stderr)
            for _, body in plain.requests:
                assert_true("web_search" not in function_names(body), body)
                assert_true("web_search directly" not in json.dumps(body), body)
            said = (result.stdout + result.stderr).count("set webSearch.model")
            assert_true(said == 1, result.stdout + result.stderr)
            assert_true(len(search_server.requests) == 1, search_server.requests)

        # Turned off by the person, it is nothing they need to be told about.
        with Server([event({"content": "quiet"})]) as plain:
            env = base_env(home, plain.url)
            env["UAGENT_PROVIDERS"] = json.dumps({"test": {"base_url": plain.url}, **providers})
            dialog = "/tools off web_search\none\n/q\n"
            result = run_dialog(root, env, dialog, "--yolo", binary=binary)
            assert_true(result.returncode == 0, result.stdout + result.stderr)
            assert_true(len(plain.requests) == 1, plain.requests)
            said = result.stdout + result.stderr
            assert_true("set webSearch.model" not in said, said)

    # No endpoint offers search: the tool is off.
    with Server([event({"content": "no tool"})]) as plain:
        result = run(root, base_env(home, plain.url), "--yolo", "-p", "search", binary=binary)
        assert_true(result.stdout.strip() == "no tool", result.stdout + result.stderr)
        assert_true("web_search" not in function_names(plain.requests[0][1]), plain.requests)


def test_search_is_offered_to_a_conversation_that_chose_its_model_late(root, home, *, binary):
    models = {"data": [{"id": "alpha"}]}
    with Server([event({"content": "answered"})], get_response=models) as server:
        env = base_env(home, server.url)
        del env["UAGENT_MODEL"]
        env["UAGENT_PROVIDERS"] = test_providers(server.url, supports=OPENROUTER_SUPPORTS)
        result = run_dialog(root, env, "1\nprobe\n/q\n", binary=binary)
        assert_true(result.returncode == 0, result.stderr)
        assert_true("web_search" in function_names(server.requests[0][1]), server.requests)


def test_setup_without_a_terminal_says_where_else_to_set_a_provider(root, home, *, binary):
    result = run(root, base_env(home, "http://127.0.0.1:9"), "setup", binary=binary)
    assert_true(result.returncode == 2, result)
    assert_true(
        "run uagent setup in one" in result.stderr and "Settings" in result.stderr, result.stderr
    )

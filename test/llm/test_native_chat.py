"""Black-box tests for the standalone C++ client. No model key or internet."""

import json
import os
import subprocess
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Event, Thread

import pytest

ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get("CPPREF_CHAT_BINARY", ROOT / "build" / "native_chat"))
pytestmark = pytest.mark.skipif(
    not BINARY.exists() and "CPPREF_CHAT_BINARY" not in os.environ,
    reason="build native_chat with -DCPPREF_WITH_CHAT=ON",
)


def completion(text=None, calls=None, reason=None):
    message = {"role": "assistant", "content": text}
    if calls:
        message.update(tool_calls=calls, reasoning_content="opaque history")
    return {
        "choices": [
            {
                "index": 0,
                "message": message,
                "finish_reason": reason or ("tool_calls" if calls else "stop"),
            }
        ]
    }


def search(call_id, limit=1, name="search_documents"):
    args = {"query": "reflection", "limit": limit, "exact_match": True}
    return {
        "id": call_id,
        "type": "function",
        "function": {"name": name, "arguments": json.dumps(args)},
    }


@contextmanager
def endpoint(*replies):
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append((self.path, self.headers.get("Authorization"), body))
            reply = replies[len(requests) - 1] if len(requests) <= len(replies) else 500
            if callable(reply):
                reply = reply()
            status = reply if isinstance(reply, int) else 200
            payload = json.dumps(
                {"error": "sensitive body"} if status != 200 else reply
            )
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            try:
                self.wfile.write(payload.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass

        def log_message(self, *_):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = Thread(target=server.serve_forever, args=(0.01,))
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}/v1/chat/completions", requests
        finally:
            server.shutdown()
            thread.join()


def chat_env(url, key=""):
    return {
        "CPPREF_CHAT_URL": url,
        "CPPREF_CHAT_MODEL": "local-model",
        "DEEPSEEK_API_KEY": "private-default-key",
        "CPPREF_CHAT_API_KEY": key,
    }


def run_cli(url, *args, key="", dialog=None):
    return subprocess.run(
        [BINARY, *args],
        input=dialog or "",
        check=False,
        env=chat_env(url, key),
        capture_output=True,
        text=True,
        timeout=10,
    )


def run_chat(url, *args, key="", dialog=None):
    mode = "查找文档" if dialog is None else "--interactive"
    return run_cli(url, *args, mode, key=key, dialog=dialog)


def test_parser_separates_options_from_literal_questions():
    with endpoint(completion("ok")) as (url, requests):
        result = run_cli(url, "--system=用中文回答", "--", "--trace")
    assert result.returncode == 0, result.stderr
    assert requests[0][2]["messages"] == [
        {"role": "system", "content": "用中文回答"},
        {"role": "user", "content": "--trace"},
    ]


@pytest.mark.parametrize(
    "args",
    [
        ["--multi", "--no-tools"],
        ["-i", "question"],
        [""],
        ["one", "two"],
        ["--max-rounds", "0"],
        ["--history-turns", "-1"],
        ["--history-turns", "2.5"],
        ["--system"],
        ["--system", "--no-tools"],
        ["--trace=yes"],
        ["--unknown"],
    ],
)
def test_parser_rejects_invalid_arguments_before_chat(args):
    with endpoint() as (url, requests):
        result = run_cli(url, *args, dialog="do not send\n")
    assert result.returncode == 2 and result.stderr
    assert not requests


def test_help_without_credentials_and_interactive_help_share_usage():
    result = subprocess.run(
        [BINARY, "--help"],
        env={"DEEPSEEK_API_KEY": ""},
        capture_output=True,
        text=True,
        check=False,
        timeout=5,
    )
    assert result.returncode == 0 and "--system" in result.stdout
    with endpoint() as (url, requests):
        session = run_cli(url, "-i", dialog="/help\n/exit\n")
    assert session.returncode == 0 and result.stdout.strip() in session.stderr
    assert not requests


def test_native_chat_replays_multiple_rounds_and_real_tool_results():
    first = completion(calls=[search("bad", "two"), search("one")])
    second = completion(calls=[search("two", 2)])
    with endpoint(first, second, completion("找到了")) as (url, requests):
        result = run_chat(url, "--trace", key="custom-key")
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "找到了"
    assert "search_documents" in result.stderr
    assert "custom-key" not in result.stderr and "opaque history" not in result.stderr
    assert len(requests) == 3
    for path, auth, body in requests:
        assert path == "/v1/chat/completions" and auth == "Bearer custom-key"
        assert body["model"] == "local-model"
        assert [t["function"]["name"] for t in body["tools"]] == ["search_documents"]
        schema = body["tools"][0]["function"]["parameters"]
        assert schema["properties"]["limit"]["type"] == "integer"
    messages = requests[-1][2]["messages"]
    assert messages[0] == {"role": "user", "content": "查找文档"}
    assert messages[1] == first["choices"][0]["message"]
    assert messages[4] == second["choices"][0]["message"]
    tools = [m for m in messages if m["role"] == "tool"]
    assert [t["tool_call_id"] for t in tools] == ["bad", "one", "two"]
    assert "expected integer" in json.loads(tools[0]["content"])["error"]
    assert len(json.loads(tools[1]["content"])["hits"]) == 1
    assert len(json.loads(tools[2]["content"])["hits"]) == 2


def test_plain_chat_sends_no_tools_or_default_key():
    with endpoint(completion("hello")) as (url, requests):
        result = run_chat(url, "--no-tools")
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "hello"
    assert requests[0][1] is None
    assert "tools" not in requests[0][2]


def test_no_tools_does_not_continue_a_tool_conversation():
    with endpoint(completion(calls=[search("one")]), completion("done")) as (
        url,
        requests,
    ):
        result = run_chat(url, "--no-tools")
    assert result.returncode != 0
    assert len(requests) == 1


def test_nonlocal_cleartext_endpoint_is_rejected_before_connecting():
    result = run_chat("http://example.invalid/v1/chat/completions")
    assert result.returncode != 0 and "HTTPS" in result.stderr


def test_missing_credentials_do_not_fall_back_to_project_key_when_explicitly_empty():
    result = subprocess.run(
        [BINARY, "hello"],
        check=False,
        env={"DEEPSEEK_API_KEY": ""},
        text=True,
        capture_output=True,
        timeout=5,
    )
    assert result.returncode != 0 and "DEEPSEEK_API_KEY" in result.stderr


def test_invalid_arguments_and_unadvertised_tools_are_errors():
    broken = search("broken")
    broken["function"]["arguments"] = "{"
    hidden = search("hidden", name="sleep_for")
    hidden["function"]["arguments"] = '{"seconds":0}'
    with endpoint(completion(calls=[broken, hidden]), completion("done")) as (
        url,
        requests,
    ):
        result = run_chat(url)
    assert result.returncode == 0, result.stderr
    messages = requests[1][2]["messages"][-2:]
    assert all("error" in json.loads(m["content"]) for m in messages)


def test_round_limit_bounds_http_requests():
    with endpoint(
        completion(calls=[search("one")]), completion(calls=[search("two")])
    ) as (url, requests):
        result = run_chat(url, "--max-rounds", "2")
    assert result.returncode != 0 and "round limit" in result.stderr
    assert len(requests) == 2


@pytest.mark.parametrize(
    "reply,error",
    [
        (401, "HTTP 401"),
        ({"choices": []}, "response"),
        (completion(""), "response"),
        (completion("partial", reason="length"), "length"),
        (completion(calls=[search("same"), search("same")]), "tool call"),
        (completion(calls=[search(str(i)) for i in range(17)]), "tool call limit"),
    ],
)
def test_failed_or_incomplete_response_is_not_a_success(reply, error):
    with endpoint(reply) as (url, requests):
        result = run_chat(url, key="custom-key")
    assert result.returncode != 0 and not result.stdout
    assert error in result.stderr
    assert "custom-key" not in result.stderr and "sensitive body" not in result.stderr
    assert len(requests) == 1


def test_followup_replays_tool_history_and_final_reply_in_order():
    first = completion(calls=[search("one")])
    answer = completion("找到一处")
    answer["choices"][0]["message"]["reasoning_content"] = "opaque history"
    with endpoint(
        first, answer, completion(calls=[search("two", 2)]), completion("两处")
    ) as (url, requests):
        result = run_chat(
            url,
            "--trace",
            "--max-rounds",
            "2",
            dialog="找一处\n再找一处\n/exit\n别发送\n",
        )
    assert result.returncode == 0, result.stderr
    assert result.stdout.splitlines() == ["找到一处", "两处"]
    assert "opaque history" not in result.stdout + result.stderr
    assert len(requests) == 4
    messages = requests[2][2]["messages"]
    assert [m["role"] for m in messages] == [
        "user",
        "assistant",
        "tool",
        "assistant",
        "user",
    ]
    assert messages[1] == first["choices"][0]["message"]
    assert messages[2]["tool_call_id"] == "one"
    assert json.loads(messages[2]["content"])["hits"]
    assert messages[3] == answer["choices"][0]["message"]
    assert messages[4]["content"] == "再找一处"


def test_reset_and_pruning_preserve_complete_turns_and_system_prompt():
    with endpoint(
        completion(calls=[search("old")]),
        completion("a"),
        completion("b"),
        completion("c"),
        completion("d"),
    ) as (url, requests):
        result = run_chat(
            url,
            "--history-turns",
            "1",
            "--system",
            "助手",
            dialog="A\nB\nC\n/reset\n\nD\n",
        )
    assert result.returncode == 0, result.stderr
    assert len(requests) == 5
    system = {"role": "system", "content": "助手"}
    for _, _, body in requests:
        assert body["messages"][0] == system and body["messages"].count(system) == 1
    assert requests[3][2]["messages"] == [
        system,
        {"role": "user", "content": "B"},
        {"role": "assistant", "content": "b"},
        {"role": "user", "content": "C"},
    ]
    assert requests[4][2]["messages"] == [system, {"role": "user", "content": "D"}]


def test_failed_turn_does_not_pollute_followup():
    with endpoint(
        completion("hello"), completion(calls=[search("bad")]), 503, completion("ok")
    ) as (url, requests):
        result = run_chat(url, dialog="你好\n失败\n继续\n")
    assert "HTTP 503" in result.stderr
    assert result.stdout.splitlines() == ["hello", "ok"]
    assert [m["content"] for m in requests[-1][2]["messages"]] == [
        "你好",
        "hello",
        "继续",
    ]


def test_multi_server_routes_local_calls_and_rejects_unqualified_name():
    calc = {
        "id": "sum",
        "type": "function",
        "function": {"name": "math__add", "arguments": '{"a": 7, "b": 5}'},
    }
    product = {
        "id": "product",
        "type": "function",
        "function": {"name": "math__multiply", "arguments": '{"a": 7, "b": 5}'},
    }
    with endpoint(
        completion(
            calls=[
                calc,
                product,
                search("doc", name="docs__search_documents"),
                search("hidden"),
            ]
        ),
        completion("ok"),
    ) as (url, requests):
        result = run_chat(url, "--multi", "--trace")
    assert result.returncode == 0, result.stderr
    assert [
        line for line in result.stderr.splitlines() if line.startswith("tool=")
    ] == ["tool=math__add", "tool=math__multiply", "tool=docs__search_documents"]
    tools = {t["function"]["name"]: t["function"] for t in requests[0][2]["tools"]}
    assert tools.keys() == {"docs__search_documents", "math__add", "math__multiply"}
    assert tools["math__multiply"]["description"]
    results = {
        m["tool_call_id"]: json.loads(m["content"])
        for m in requests[-1][2]["messages"]
        if m["role"] == "tool"
    }
    assert results["sum"] == 12
    assert results["product"] == 35
    assert len(results["doc"]["hits"]) == 1
    assert "error" in results["hidden"]


def test_cancel_is_read_while_http_is_blocked_and_next_question_still_works():
    started, release = Event(), Event()

    def blocked():
        started.set()
        release.wait(10)
        return completion("discard me")

    with endpoint(blocked, completion("recovered")) as (url, requests):
        proc = subprocess.Popen(
            [BINARY, "--interactive"],
            env=chat_env(url),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            proc.stdin.write("first\n")
            proc.stdin.flush()
            assert started.wait(3), "no model request started"
            out, err = proc.communicate("/cancel\nnext\n/exit\n", timeout=5)
        finally:
            release.set()
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    assert "cancelled" in err and out.strip() == "recovered"
    assert requests[1][2]["messages"] == [{"role": "user", "content": "next"}]

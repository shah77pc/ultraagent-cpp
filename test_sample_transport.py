"""Exercise the real native executable against a loopback HTTP/SSE fixture only."""

import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading


ROUTE = "/api/frame/sample/call?org="
TASK = "Check naïve JSON: 東京 👋"
FIRST = "A streamed café 👋"
TOOL_TEXT = '<tool name="write_file"><path>untouched.txt</path><content>fixture</content></tool>'
UNPUBLISHED = "FIXTURE_PRIVATE_DIAGNOSTIC"
NOTE = "Remember that the release label is aurora-42."
ACK = "I recorded the release label."
FOLLOW_UP = "What did I just tell you?"
FAILED_REQUEST = "Remember the backup label is meadow-17."
LONG_REQUEST = "Read back a long fixture response."
LONG_REPLY = "The head of the reply. " + "\u6771" * 15000 + " The tail of the reply."
PARALLEL_TASKS = ("Check one side task.", "Check another side task.", "Check the last side task.")


def event(kind, **fields):
    body = json.dumps({"type": kind, **fields}, ensure_ascii=False).encode("utf-8")
    return b"data: " + body + b"\r\n\r\n"


class Fixture(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.server.requests.append((self.command, self.path, {}, b""))
        self.respond(404)

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        headers = {key.lower(): value for key, value in self.headers.items()}
        self.server.requests.append((self.command, self.path, headers, raw))
        case = self.path.removeprefix(ROUTE)
        if case == "success":
            self.begin_stream()
            self.chunk(b": keepalive\r\n\r\n" + event("start") + event("thinking", text=UNPUBLISHED))
            first = event("text", text=FIRST + "\n")
            cut = first.index("é".encode("utf-8")) + 1
            self.chunk(first[:cut])
            self.chunk(first[cut:])  # split a UTF-8 code point inside a data line
            self.server.incremental = self.server.allow_finish.wait(timeout=7)
            self.chunk(event("text", text=TOOL_TEXT) + b"data: [DONE]\r\n\r\n" + event("done"))
            self.end_stream()
        elif case == "default":
            self.begin_stream()
            self.chunk(event("text", text="Default model reply") + event("done"))
            self.end_stream()
        elif case in ("conversation", "parallel"):
            task = json.loads(raw)["messages"][-1]["content"]
            if case == "parallel":
                if task == FOLLOW_UP:
                    self.server.parallel_release.set()
                else:
                    self.server.parallel_started.wait(timeout=8)
                    if task in PARALLEL_TASKS and not self.server.parallel_release.wait(timeout=8):
                        raise RuntimeError("The follow-up waited for unfinished side tasks")
            self.begin_stream()
            if task == FAILED_REQUEST:
                self.chunk(event("text", text="Discard this unfinished reply.") + event("error"))
            else:
                reply = {NOTE: ACK, LONG_REQUEST: LONG_REPLY}.get(task, "Fixture follow-up reply.")
                self.chunk(event("text", text=reply) + event("done"))
            self.end_stream()
        elif case == "redirect":
            self.respond(307, Location=ROUTE + "unexpected")
        elif case == "limited":
            self.respond(429, UNPUBLISHED.encode(), **{"Retry-After": "0"})
        elif case == "content_type":
            self.respond(200, event("text", text=UNPUBLISHED) + event("done"), **{"Content-Type": "text/html"})
        else:
            pieces = {
                "empty": event("done"),
                "truncated": event("text", text="Partial reply"),
                "error": event("error", message=UNPUBLISHED),
                "malformed": b"data: {broken\n\n",
            }
            if case not in pieces:
                self.respond(404)
                return
            self.begin_stream()
            self.chunk(pieces[case])
            self.end_stream()

    def respond(self, status, body=b"", **headers):
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, value)
        self.send_header("Connection", "close")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def begin_stream(self):
        self.send_response(200)
        self.send_header("Content-Type", "Text/Event-Stream; charset=utf-8")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Connection", "close")
        self.end_headers()

    def chunk(self, data):
        self.wfile.write(f"{len(data):X}\r\n".encode() + data + b"\r\n")
        self.wfile.flush()

    def end_stream(self):
        try:
            self.wfile.write(b"0\r\n\r\n")
        except (BrokenPipeError, ConnectionResetError):
            pass  # The client may close as soon as it sees done or an error event.


def run_streaming(argv, env, gate):
    with subprocess.Popen(argv, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as child:
        lines = []

        def collect():
            for line in child.stdout:
                lines.append(line)
                if FIRST.encode("utf-8") in line:
                    gate.set()  # The fixture won't send done until this text is visible.

        reader = threading.Thread(target=collect, daemon=True)
        reader.start()
        try:
            status = child.wait(timeout=15)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()
            raise
        finally:
            gate.set()
            reader.join(timeout=3)
        return status, b"".join(lines).decode("utf-8", "replace")


def check_conversation(exe, workspace, url, env, server):
    workspace.mkdir()
    history = workspace / ".ultraagent" / "history.json"

    def launch(*tasks, persist=True, expected_status=0, parallel=False):
        start = len(server.requests)
        if parallel:
            server.parallel_started = threading.Barrier(4)
            server.parallel_release = threading.Event()
        flags = [] if persist else ["--no-history"]
        for task in tasks:
            flags.extend(["--task", task])
        endpoint = url.removesuffix("conversation") + "parallel" if parallel else url
        result = subprocess.run([exe, "--workspace", str(workspace), "--sample-url", endpoint,
                                 "--no-tools", *flags], env=env, capture_output=True, timeout=15)
        assert result.returncode == expected_status, (result.stdout[-500:], result.stderr)
        payloads = [json.loads(request[3])["messages"] for request in server.requests[start:]]
        by_task = {messages[-1]["content"]: messages for messages in payloads}
        assert len(payloads) == len(tasks) and set(by_task) == set(tasks), list(by_task)
        return [by_task[task] for task in tasks]

    first, second, *_, last = launch(NOTE, *PARALLEL_TASKS, FOLLOW_UP, persist=False, parallel=True)
    assert len(first) == 2 and not history.exists()
    assert second[1:] == [{"role": "user", "content": NOTE}, {"role": "user", "content": PARALLEL_TASKS[0]}], second
    assert last[1:] == [{"role": "user", "content": NOTE}, {"role": "assistant", "content": ACK},
                         *({"role": "user", "content": task} for task in (*PARALLEL_TASKS, FOLLOW_UP))], last

    *_, long_follow_up = launch(LONG_REQUEST, *PARALLEL_TASKS, FOLLOW_UP, persist=False, parallel=True)
    reply = long_follow_up[2]
    assert reply["role"] == "assistant" and reply["content"].startswith("The head of the reply.")
    assert reply["content"].endswith("The tail of the reply.") and len(reply["content"].encode()) < 24 * 1024

    _, second = launch(NOTE, FOLLOW_UP)
    assert second[1]["content"] == NOTE and NOTE not in second[0]["content"], second
    entries = json.loads(history.read_text(encoding="utf-8"))["entries"]
    assert len(entries) == 2 and entries[0]["response"] == ACK, entries
    launch(FAILED_REQUEST, expected_status=1)
    restarted, = launch("What was the backup label?")
    assert NOTE in restarted[0]["content"] and ACK in restarted[0]["content"], restarted
    assert FAILED_REQUEST in restarted[0]["content"] and "Discard this unfinished reply" not in restarted[0]["content"]
    before = history.read_bytes()
    private, = launch(FOLLOW_UP, persist=False)
    assert NOTE not in private[0]["content"] and history.read_bytes() == before


def main(exe):
    with tempfile.TemporaryDirectory(prefix="ultraagent-sample-") as workspace:
        env = os.environ.copy()
        env.update(ULTRAAGENT_SAMPLE_SLUG="fixture-slug", ULTRAAGENT_SAMPLE_TOKEN="fixture-token",
                   ULTRAAGENT_SAMPLE_TIER="fixture-tier")
        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
            server.requests = []
            server.allow_finish = threading.Event()
            server.incremental = False
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            base = f"http://127.0.0.1:{server.server_port}{ROUTE}"

            def argv(url, *flags, tools=False):
                return [exe, "--workspace", workspace, "--sample-url", url, *flags,
                        *([] if tools else ["--no-tools"]), "--task", TASK]

            def run_case(url, *flags, settings=env, tools=False):
                return subprocess.run(argv(url, *flags, tools=tools), env=settings, capture_output=True,
                                      encoding="utf-8", errors="replace", timeout=12)

            try:
                code, output = run_streaming(argv(base + "success", "--model", "fixture-model"), env, server.allow_finish)
                assert code == 0 and FIRST in output and TOOL_TEXT in output, output
                assert server.incremental, "Text did not arrive before done"
                assert UNPUBLISHED not in output and "fixture-token" not in output, output
                assert not (Path(workspace) / "untouched.txt").exists(), "Plain reply text must not execute tools"
                assert len(server.requests) == 1, server.requests
                method, path, headers, raw = server.requests[0]
                assert (method, path) == ("POST", ROUTE + "success"), (method, path)
                assert headers["content-type"] == "application/json" and headers["accept"] == "text/event-stream", headers
                assert not {"authorization", "proxy-authorization", "cookie", "origin", "referer"}.intersection(headers), headers
                assert headers["user-agent"].startswith("UltraAgent/"), headers
                payload = json.loads(raw)
                assert set(payload) == {"slug", "token", "modelTier", "model", "messages"}, payload
                assert payload["slug"] == "fixture-slug" and payload["token"] == "fixture-token", payload
                assert payload["model"] == "fixture-model" and payload["modelTier"] == "fixture-tier", payload
                assert TASK.encode("utf-8") in raw, raw
                first, task = payload["messages"]
                assert first["role"] == "user" and set(first) == {"role", "content"}, first
                assert "Tools are not available" in first["content"] and "Current coordination snapshot" in first["content"], first
                assert task == {"role": "user", "content": TASK}, task

                no_tier = env.copy()
                del no_tier["ULTRAAGENT_SAMPLE_TIER"]
                default = run_case(base + "default", settings=no_tier)
                assert default.returncode == 0 and "Default model reply" in default.stdout, default
                default_payload = json.loads(server.requests[-1][3])
                assert "model" not in default_payload and default_payload["modelTier"] == "default", default_payload

                for case, explanation in {"redirect": "HTTP 307", "limited": "HTTP 429", "empty": "without any text",
                                          "error": "error event", "truncated": "ended before done",
                                          "content_type": "not text/event-stream", "malformed": "malformed SSE event"}.items():
                    count = len(server.requests)
                    failure = run_case(base + case)
                    combined = failure.stdout + failure.stderr
                    assert failure.returncode == 1 and explanation in combined, (case, failure)
                    assert UNPUBLISHED not in combined and "fixture-token" not in combined, combined
                    assert len(server.requests) == count + 1, f"Unexpected retry or redirect for {case}"

                check_conversation(exe, Path(workspace) / "conversation", base + "conversation", env, server)

                count = len(server.requests)
                for url in ("", base.replace("127.0.0.1", "localhost"), base + "test&extra=not-allowed"):
                    failure = run_case(url)
                    assert failure.returncode == 1 and "--sample-url must be" in failure.stderr, failure
                failure = run_case(base + "success", tools=True)
                assert failure.returncode == 1 and "requires --no-tools" in failure.stderr, failure
                missing_token = env.copy()
                del missing_token["ULTRAAGENT_SAMPLE_TOKEN"]
                failure = run_case(base + "success", settings=missing_token)
                assert failure.returncode == 1 and "Set ULTRAAGENT_SAMPLE_SLUG and ULTRAAGENT_SAMPLE_TOKEN" in failure.stderr, failure
                assert len(server.requests) == count, "Invalid configurations must not make a request"
            finally:
                server.allow_finish.set()
                server.shutdown()
                thread.join(timeout=3)
    print("Passed loopback JSON POST, live UTF-8 SSE deltas, conversation memory, and fail-closed sample mode")


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))

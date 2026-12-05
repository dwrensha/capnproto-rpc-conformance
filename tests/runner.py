"""Exercise failure reporting and enforce the deadline against a silent adapter."""
import json
import shlex
from pathlib import Path
import subprocess
import sys
import tempfile

runner, reference = sys.argv[1:]
with tempfile.TemporaryDirectory() as directory:
    adapter = Path(directory) / "adapter"
    for body, expected in [("exit 1", "fail"), ("exec sleep 5", "timeout")]:
        adapter.write_text("#!/bin/sh\n" + body + "\n")
        adapter.chmod(0o755)
        result = subprocess.run(
            [runner, "--adapter", str(adapter), "--case", "caller-chain",
             "--json", "--timeout", "0.3"], stdout=subprocess.PIPE, timeout=3)
        assert result.returncode == 1, result
        report = json.loads(result.stdout)
        assert (report["passed"], report["total"]) == (0, 1), report
        assert report["cases"][0]["status"] == expected, report

    # Give the real client a different workload from the one the wire peer expects.
    # A client that waits after branch #1 must stall at the gate. A call on the
    # wrong object must produce an assertion failure before the deadline.
    script = Path(directory) / "client.case"
    adapter.write_text("#!/bin/sh\nexec " + shlex.quote(reference) + " client "
                       + shlex.quote(str(script)) + "\n")
    for actions, expected, diagnostic in [
        ("branch 0 4\nsync\nbranch 1 7\nread 2 47", "timeout", "Holding branch question"),
        ("branch 0 4\nread 0 0", "fail", "wrong call target"),
    ]:
        script.write_text("caller\n" + actions + "\n")
        result = subprocess.run(
            [runner, "--adapter", str(adapter), "--case", "caller-chain",
             "--json", "--timeout", "1"], stdout=subprocess.PIPE, timeout=4)
        case = json.loads(result.stdout)["cases"][0]
        assert result.returncode == 1 and case["status"] == expected, case
        assert diagnostic in case["peer_log"], case

    # Bypass the echoed capability using the original local reference. This
    # models a premature switch to local delivery while early calls are held.
    script.write_text("caller loopback\nlocal 80\necho 0 1\nnext 2 80\nnext 2 81\n"
                      "await 2\nnext 1 82\nnext 1 83\nread 0 0\nsync\nnext 1 84\n")
    result = subprocess.run(
        [runner, "--adapter", str(adapter), "--case", "caller-loopback-order",
         "--json", "--timeout", "3"], stdout=subprocess.PIPE, timeout=5)
    case = json.loads(result.stdout)["cases"][0]
    assert result.returncode == 1 and case["status"] == "fail", case
    assert "unexpected result" in case["adapter_log"], case
    assert "queued frames in arrival order" in case["peer_log"], case

    # Keep the wire calls identical but assign one read's failure to its neighbor.
    script.write_text("caller reverse\nnext 0 0\nreject 0\nread 0 0\nnext 0 1\n"
                      "next 0 2\nsync\nread 0 0\nnext 0 3\n")
    result = subprocess.run(
        [runner, "--adapter", str(adapter), "--case", "caller-interleaved-exception",
         "--json", "--timeout", "3"], stdout=subprocess.PIPE, timeout=5)
    case = json.loads(result.stdout)["cases"][0]
    assert result.returncode == 1 and case["status"] == "fail", case
    assert "read unexpectedly succeeded" in case["adapter_log"], case
    lines = case["peer_log"].splitlines()
    held = [line.split()[2] for line in lines if line.startswith("Holding question ")]
    returned = [line.split()[2] for line in lines if line.startswith("Returning question ")]
    assert len(held) == 5 and returned == held[::-1], case

    # Expect success for one of the unanswered reads. The client must report
    # the transport failure to that call once all three reads reach the peer.
    # The same holds when the peer announces the failure with Abort.
    for schedule in ("disconnect", "abort"):
        script.write_text(f"caller {schedule}\nread 0 0\nsync\nreject 0\nread 0 0\n"
                          "reject 0\nsync\nreject 0\n")
        result = subprocess.run(
            [runner, "--adapter", str(adapter), "--case", f"caller-{schedule}",
             "--json", "--timeout", "3"], stdout=subprocess.PIPE, timeout=5)
        case = json.loads(result.stdout)["cases"][0]
        assert result.returncode == 1 and case["status"] == "fail", case
        assert case["peer_log"].count("until disconnect") == 3, case
        assert case["adapter_log"], case

    # Expect a counter that omits the peer's callback through the retained alias.
    script.write_text("caller callback-aliases\nlocal 40\ninvoke 0 1 40\ninvoke 0 1 41\nsync\n"
                      "read 0 0\nsync\nnext 1 42\nread 0 0\n")
    result = subprocess.run(
        [runner, "--adapter", str(adapter), "--case", "caller-callback-aliases",
         "--json", "--timeout", "3"], stdout=subprocess.PIPE, timeout=5)
    case = json.loads(result.stdout)["cases"][0]
    assert result.returncode == 1 and case["status"] == "fail", case
    assert "unexpected result" in case["adapter_log"], case

    # Retain the echo result through the final read. The retained root still
    # works, but the independent credit on the discarded export is outstanding.
    script.write_text("caller finish-crossing\nnext 0 0\nsync\necho 0 0\nread 0 0\n"
                      "read 0 0\nnext 0 1\nread 0 0\n")
    result = subprocess.run(
        [runner, "--adapter", str(adapter), "--case", "caller-finish-crossing",
         "--json", "--timeout", "1"], stdout=subprocess.PIPE, timeout=4)
    case = json.loads(result.stdout)["cases"][0]
    assert result.returncode == 1 and case["status"] == "timeout", case
    assert "waiting for discarded echo reference" in case["peer_log"], case

    script.write_text("caller redirect\nlocal 40\ninvoke 0 1 40\nsync\necho-next 0 0 1\n")
    result = subprocess.run(
        [runner, "--adapter", str(adapter), "--case", "caller-redirected-result",
         "--json", "--timeout", "3"], stdout=subprocess.PIPE, timeout=5)
    case = json.loads(result.stdout)["cases"][0]
    assert result.returncode == 1 and case["status"] == "fail", case
    assert "unexpected result" in case["adapter_log"] and "redirects to question" in case["peer_log"], case

    # Take the direct route while the early next is still in transit.
    for case_id, workload, first in [
        ("caller-tribble-receiver-hosted",
         "caller tribble\nreflect-echo 0\nnext 1 0\nawait 1\n"
         "next 0 1\nread 0 0\nsync\nnext 0 2\n", 0),
        ("caller-tribble-resolve",
         "caller tribble-resolve\nbegin 0\nreflect-echo 2\nnext 1 40\nadvance 0 fulfill\n"
         "next 2 41\nread 0 0\nsync\nnext 2 42\n", 40),
    ]:
        script.write_text(workload)
        result = subprocess.run(
            [runner, "--adapter", str(adapter), "--case", case_id, "--json", "--timeout", "3"],
            stdout=subprocess.PIPE, timeout=5)
        case = json.loads(result.stdout)["cases"][0]
        assert result.returncode == 1 and case["status"] == "fail", case
        assert f"Early next received {first + 1} (expected {first})" in case["peer_log"], case

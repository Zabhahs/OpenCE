"""The real jobs (port/linux/src/jobs.c, debug.jobs): each item of a job done exactly once with 0 to 3 workers,
a job left to the workers complete when its wait returns, and the same under ThreadSanitizer."""

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from harness import CHECK_FAILED, HARNESS, build, mutated, read, run  # noqa: E402

CASES = [f"{case}-{workers}" for case in ("each-once", "left-to-workers") for workers in (0, 1, 2, 3)]

# a fault in jobs.c and the case that must catch it
NEGATIVE_CONTROLS = {
    # a slice as long as the grain past the job's end
    "slice-past-end": (("count = job->item_count - first < job->grain ? job->item_count - first : job->grain;",
                        "count = job->grain;"), "each-once-0"),
    # the wait returns while a worker still has the last slice
    "wait-not-for-workers": (("while (__atomic_load_n(&job->remaining, __ATOMIC_ACQUIRE) || job->workers)",
                              "while (0)"), "left-to-workers-1"),
    # the starting thread leaves the slices no worker took
    "no-help": (("\tjob_take(job);\n#ifdef JOBS_THREADS\n\tif (job->queued == _job_listed)",
                 "\t(void)0;\n#ifdef JOBS_THREADS\n\tif (job->queued == _job_listed)"), "each-once-0"),
}


def generated(fault=None):
    header = read("port/linux/include/halo_jobs.h")
    code = read("port/linux/src/jobs.c")
    if fault:
        code = mutated(code, *fault)
    code = re.sub(r"^#include .*$", "", header + "\n" + code, flags=re.M)
    return (("under_test.inc", code + "\n"),)


@pytest.mark.parametrize("case", CASES)
def test_case(case):
    status, output = run(build("jobs", generated()), case)
    assert status == 0, output


@pytest.mark.parametrize("control", NEGATIVE_CONTROLS)
def test_negative_control(control):
    fault, case = NEGATIVE_CONTROLS[control]
    status, output = run(build("jobs", generated(fault)), case)
    assert status == CHECK_FAILED, f"jobs.c with a fault ({control}) passed '{case}': the test cannot see it"


@pytest.mark.skipif(os.name == "nt", reason="ThreadSanitizer is not on this platform")
@pytest.mark.parametrize("case", ["each-once-3", "left-to-workers-2"])
def test_thread_sanitizer(case):
    work = Path(tempfile.mkdtemp(prefix="jobs-tsan-"))
    for name, text in generated():
        (work / name).write_text(text)
    executable = work / "jobs-tsan"
    command = [os.environ.get("CC", "clang"), "-std=gnu99", "-O1", "-g", "-fsanitize=thread", "-Wall",
               "-Wno-unused-function", "-I", str(HARNESS / "include"), "-I", str(work),
               str(HARNESS / "tests" / "jobs.c"), "-o", str(executable), "-lpthread"]
    result = subprocess.run(command, capture_output=True, text=True)
    assert result.returncode == 0, f"jobs.c does not compile with ThreadSanitizer:\n{result.stderr}"
    result = subprocess.run([str(executable), case], capture_output=True, text=True, errors="replace", timeout=120,
                            env={**os.environ, "TSAN_OPTIONS": "halt_on_error=1"})
    output = result.stdout + result.stderr
    assert result.returncode == 0 and "ThreadSanitizer" not in output, output

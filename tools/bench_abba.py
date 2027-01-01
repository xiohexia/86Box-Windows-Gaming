#!/usr/bin/env python3
"""
ABBA interleaved benchmark harness & statistical judge for 86Box.

Key safeguards:
  - Isolated scratch VM staging + mandatory `--snapshot-overlay` and `--assume_moved_vm`
    (real VHDs/NVRs/cfgs are never mutated and registered VM Manager VMs never block on
    the modal "Moved/Copied VM" dialog).
  - ABBA interleaved scheduling (`A, B, B, A` blocks) to cancel thermal and OS drift.
  - Architectural parity verification (`parity=0x...`, `tsc`, `CS:EIP`) + Large-Page parity.
  - Deterministic SplitMix64 2,000-resample percentile bootstrap 95% CI over paired ratios.
  - Two-sided Welch's t-test (exact regularized incomplete beta p-value, stdlib only).
  - Schema-1 JSON report output & `--compare` regression gate.

Examples:
  # Self-test statistical engine, parity evaluator, and log/staging helpers
  python3 tools/bench_abba.py --self-test

  # Compare two 86Box builds on a snapshot
  python3 tools/bench_abba.py \\
      --baseline build/regular/src/86Box.exe \\
      --candidate build/regular_v3/src/86Box.exe \\
      --vm "C:/Users/xiohe/86Box VMs/2026_Fast" \\
      --roms "Z:/86Box/86Box-Windows-64-b11028/roms" \\
      --snapshot "C:/Users/xiohe/86Box VMs/2026_Fast/nfsug2_race_bench_7.86snap" \\
      --run-ms 5500 --rounds 3 --warmup 1 --pin-mask 0xFFFF --radeon-log
"""

from __future__ import annotations

import argparse
import ctypes
import dataclasses
from dataclasses import dataclass
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple


# ---------------------------------------------------------------------------
# Deterministic SplitMix64 PRNG & Statistical Engine (zero external deps)
# ---------------------------------------------------------------------------

class SplitMix64:
    """Deterministic 64-bit PRNG for reproducible bootstrap resampling."""

    def __init__(self, seed: int = 0x9E3779B97F4A7C15) -> None:
        self.state = seed & 0xFFFFFFFFFFFFFFFF

    def next_u64(self) -> int:
        self.state = (self.state + 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF
        z = self.state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
        return z ^ (z >> 31)

    def randrange(self, n: int) -> int:
        if n <= 1:
            return 0
        return self.next_u64() % n


def percentile(sorted_vals: Sequence[float], p: float) -> float:
    """Linearly interpolated percentile (p in [0.0, 1.0]) on pre-sorted data."""
    n = len(sorted_vals)
    if n == 0:
        return 0.0
    if n == 1:
        return float(sorted_vals[0])
    pos = p * (n - 1)
    lo = int(math.floor(pos))
    hi = min(lo + 1, n - 1)
    frac = pos - lo
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac


def describe(vals: Sequence[float]) -> Dict[str, Any]:
    n = len(vals)
    if n == 0:
        return {
            "n": 0, "median": 0.0, "mad": 0.0, "mean": 0.0,
            "stdev": 0.0, "cv_pct": 0.0, "q1": 0.0, "q3": 0.0,
            "min": 0.0, "max": 0.0,
        }
    s = sorted(float(v) for v in vals)
    med = percentile(s, 0.5)
    abs_devs = sorted(abs(v - med) for v in s)
    mad = percentile(abs_devs, 0.5)
    mean = sum(s) / n
    if n > 1:
        var = sum((v - mean) ** 2 for v in s) / (n - 1)
        stdev = math.sqrt(max(0.0, var))
    else:
        stdev = 0.0
    cv_pct = (100.0 * stdev / mean) if mean > 0.0 else 0.0
    return {
        "n": n,
        "median": round(med, 3),
        "mad": round(mad, 3),
        "mean": round(mean, 3),
        "stdev": round(stdev, 3),
        "cv_pct": round(cv_pct, 2),
        "q1": round(percentile(s, 0.25), 3),
        "q3": round(percentile(s, 0.75), 3),
        "min": round(s[0], 3),
        "max": round(s[-1], 3),
    }


def _betacf(a: float, b: float, x: float) -> float:
    """Continued fraction for incomplete beta I_x(a, b) (Lentz's method)."""
    max_iter = 200
    eps = 3.0e-12
    fpmin = 1.0e-30

    qab = a + b
    qap = a + 1.0
    qam = a - 1.0
    c = 1.0
    d = 1.0 - qab * x / qap
    if abs(d) < fpmin:
        d = fpmin
    d = 1.0 / d
    h = d

    for m in range(1, max_iter + 1):
        m2 = 2 * m
        aa = m * (b - m) * x / ((qam + m2) * (a + m2))
        d = 1.0 + aa * d
        if abs(d) < fpmin:
            d = fpmin
        c = 1.0 + aa / c
        if abs(c) < fpmin:
            c = fpmin
        d = 1.0 / d
        h *= d * c

        aa = -(a + m) * (qab + m) * x / ((a + m2) * (qap + m2))
        d = 1.0 + aa * d
        if abs(d) < fpmin:
            d = fpmin
        c = 1.0 + aa / c
        if abs(c) < fpmin:
            c = fpmin
        d = 1.0 / d
        delta = d * c
        h *= delta
        if abs(delta - 1.0) < eps:
            break
    return h


def regularized_incomplete_beta(a: float, b: float, x: float) -> float:
    if x <= 0.0:
        return 0.0
    if x >= 1.0:
        return 1.0
    bt = math.exp(
        math.lgamma(a + b) - math.lgamma(a) - math.lgamma(b)
        + a * math.log(x) + b * math.log(1.0 - x)
    )
    if x < (a + 1.0) / (a + b + 2.0):
        return bt * _betacf(a, b, x) / a
    return 1.0 - bt * _betacf(b, a, 1.0 - x) / b


def welch_t_pvalue(xs: Sequence[float], ys: Sequence[float]) -> float:
    """Two-sided Welch's t-test p-value (exact Student-t CDF via incomplete beta)."""
    nx, ny = len(xs), len(ys)
    if nx < 2 or ny < 2:
        return 1.0
    mx = sum(xs) / nx
    my = sum(ys) / ny
    vx = sum((x - mx) ** 2 for x in xs) / (nx - 1)
    vy = sum((y - my) ** 2 for y in ys) / (ny - 1)
    sx2 = vx / nx
    sy2 = vy / ny
    se2 = sx2 + sy2
    if se2 <= 0.0:
        return 1.0 if abs(mx - my) < 1e-12 else 0.0
    t_stat = abs(mx - my) / math.sqrt(se2)
    denom = (sx2 * sx2) / (nx - 1) + (sy2 * sy2) / (ny - 1)
    df = (se2 * se2) / denom if denom > 0.0 else float(nx + ny - 2)
    x = df / (df + t_stat * t_stat)
    p = regularized_incomplete_beta(df / 2.0, 0.5, x)
    return max(0.0, min(1.0, p))


def bootstrap_paired_speedup_ci(
    a_ms: Sequence[float],
    b_ms: Sequence[float],
    resamples: int = 2000,
    seed: int = 0x51A7B00757A71571,
) -> Tuple[float, float, float]:
    """
    Compute (median_speedup, ci95_lo, ci95_hi) over paired speedup ratios r_i = a_i / b_i.
    Speedup > 1.0 means candidate B is faster than baseline A.
    """
    n = min(len(a_ms), len(b_ms))
    if n == 0:
        return (1.0, 1.0, 1.0)
    ratios = [a_ms[i] / b_ms[i] for i in range(n) if b_ms[i] > 0.0]
    if not ratios:
        return (1.0, 1.0, 1.0)
    m = len(ratios)
    obs_med = percentile(sorted(ratios), 0.5)
    if m == 1:
        return (obs_med, obs_med, obs_med)

    rng = SplitMix64(seed)
    boot_meds: List[float] = []
    for _ in range(resamples):
        sample = [ratios[rng.randrange(m)] for _ in range(m)]
        sample.sort()
        boot_meds.append(percentile(sample, 0.5))
    boot_meds.sort()
    return (obs_med, percentile(boot_meds, 0.025), percentile(boot_meds, 0.975))


def evaluate_parity(
    parity_a: Set[str],
    parity_b: Set[str],
    no_parity: bool = False,
) -> Tuple[bool, str]:
    """
    Evaluate architectural parity across Arm A and Arm B parity hash sets.
    Only enforces equality when both arms emit parity hashes and `--no-parity` is not set.
    """
    if no_parity:
        return (True, "skipped")
    if not parity_a and not parity_b:
        return (True, "not_emitted")
    if not parity_a or not parity_b:
        missing = "A" if not parity_a else "B"
        return (True, f"partial_not_emitted (arm {missing} did not emit parity)")
    if parity_a == parity_b and len(parity_a) == 1:
        return (True, f"exact_match (0x{next(iter(parity_a))})")
    if len(parity_a) > 1 or len(parity_b) > 1:
        return (
            False,
            f"nondeterministic (A={len(parity_a)} unique, B={len(parity_b)} unique; pass --no-parity if expected)",
        )
    return (
        False,
        f"DIFFER (A=0x{next(iter(parity_a), 'none')} vs B=0x{next(iter(parity_b), 'none')})",
    )


def judge_paired(
    a_ms: Sequence[float],
    b_ms: Sequence[float],
    parity_ok: bool = True,
    large_page_ok: bool = True,
    min_effect_pct: float = 2.0,
    max_cv_pct: float = 10.0,
    max_rel_mad_pct: float = 5.0,
    min_pairs: int = 6,
) -> Dict[str, Any]:
    """Classify paired ABBA results into a statistically guarded verdict."""
    stats_a = describe(a_ms)
    stats_b = describe(b_ms)
    med_sp, ci_lo, ci_hi = bootstrap_paired_speedup_ci(a_ms, b_ms)
    welch_p = welch_t_pvalue(a_ms, b_ms)
    pct_speedup = (med_sp - 1.0) * 100.0
    n_pairs = min(len(a_ms), len(b_ms))

    rel_mad_a = (100.0 * stats_a["mad"] / stats_a["median"]) if stats_a["median"] > 0 else 0.0
    rel_mad_b = (100.0 * stats_b["mad"] / stats_b["median"]) if stats_b["median"] > 0 else 0.0
    noisy = (
        stats_a["cv_pct"] > max_cv_pct
        or stats_b["cv_pct"] > max_cv_pct
        or rel_mad_a > max_rel_mad_pct
        or rel_mad_b > max_rel_mad_pct
    )

    floor_hi = 1.0 + (min_effect_pct / 100.0)
    floor_lo = 1.0 - (min_effect_pct / 100.0)

    if not parity_ok:
        verdict = "PARITY_FAILED"
        reason = "architectural_parity_mismatch"
    elif not large_page_ok:
        verdict = "LARGE_PAGE_MISMATCH"
        reason = "asymmetric_large_pages"
    elif n_pairs < min_pairs:
        verdict = "INCONCLUSIVE"
        reason = f"insufficient_samples (n={n_pairs} < {min_pairs})"
    elif noisy:
        verdict = "INCONCLUSIVE"
        reason = "noisy_host"
    elif ci_lo > 1.0 and med_sp >= floor_hi:
        verdict = "FASTER"
        reason = "significant_speedup"
    elif ci_hi < 1.0 and med_sp <= floor_lo:
        verdict = "SLOWER"
        reason = "significant_regression"
    elif ci_lo >= floor_lo and ci_hi <= floor_hi:
        verdict = "EQUIVALENT"
        reason = "within_effect_floor"
    else:
        verdict = "INCONCLUSIVE"
        reason = "ci_overlaps_1.0"

    return {
        "pairs": n_pairs,
        "median_speedup": round(med_sp, 4),
        "pct_speedup": round(pct_speedup, 2),
        "ci95_lo": round(ci_lo, 4),
        "ci95_hi": round(ci_hi, 4),
        "welch_p": round(welch_p, 6),
        "verdict": verdict,
        "reason": reason,
        "baseline": stats_a,
        "candidate": stats_b,
    }


# ---------------------------------------------------------------------------
# 86Box Process / Scratch Staging / Log Parsing
# ---------------------------------------------------------------------------

@dataclass
class RunSample:
    arm: str
    round_idx: int
    seq_idx: int
    wall_ms: float
    proc_wall_ms: float
    guest_ms: int
    rate_pct: float
    tsc: int
    cs_eip: str
    halted: int
    parity: str
    large_pages: bool
    exit_code: int
    rad_p95_max_ms: float = 0.0
    rad_max_ms: float = 0.0


RUN_LIMIT_RE = re.compile(
    r"snapshot:\s*run limit reached\s*\("
    r"(\d+)\s*ms,\s*wall=([\d.]+)\s*ms,\s*rate=([\d.]+)%,\s*"
    r"tsc=(\d+),\s*CS:EIP=([0-9A-Fa-f]+:[0-9A-Fa-f]+),\s*halted=(-?\d+)"
    r"(?:,\s*parity=0x([0-9A-Fa-f]+))?"
    r"\)"
)
RADEON_DT_RE = re.compile(r"dt=([\d.]+)/([\d.]+)/([\d.]+)ms\(vg=(\d+),h=(\d+)\)")
CFG_PATH_KEYS = re.compile(
    r"^\s*((?:hdd|fdd|cdrom|rdisk|mo|zip|cassette)_\d+_(?:fn|image_path)|monitor_edid_path)\s*=\s*(.+?)\s*$"
)


def parse_86box_log(text: str) -> Dict[str, Any]:
    out: Dict[str, Any] = {
        "found": False,
        "guest_ms": 0,
        "wall_ms": 0.0,
        "rate_pct": 0.0,
        "tsc": 0,
        "cs_eip": "",
        "halted": 0,
        "parity": "",
        "large_pages": False,
        "rad_p95_max_ms": 0.0,
        "rad_max_ms": 0.0,
    }
    for line in text.splitlines():
        if "Large pages: allocated" in line or "Large pages enabled" in line:
            out["large_pages"] = True
        m = RUN_LIMIT_RE.search(line)
        if m:
            out["found"] = True
            out["guest_ms"] = int(m.group(1))
            out["wall_ms"] = float(m.group(2))
            out["rate_pct"] = float(m.group(3))
            out["tsc"] = int(m.group(4))
            out["cs_eip"] = m.group(5).upper()
            out["halted"] = int(m.group(6))
            out["parity"] = (m.group(7) or "").lower()
        rm = RADEON_DT_RE.search(line)
        if rm:
            p95 = float(rm.group(2))
            mx = float(rm.group(3))
            if p95 > out["rad_p95_max_ms"]:
                out["rad_p95_max_ms"] = p95
            if mx > out["rad_max_ms"]:
                out["rad_max_ms"] = mx
    return out


def resolve_vm_asset_path(vm_dir: Path, raw_val: str) -> str:
    val = raw_val.strip()
    if not val or val.startswith("<"):
        return val
    p = Path(val)
    if p.is_absolute():
        return val
    direct = (vm_dir / val).resolve()
    if direct.exists():
        return direct.as_posix()
    # Fallback: check parent directories for relative paths such as ../../hdd/foo.vhd
    stripped = val
    while stripped.startswith("../") or stripped.startswith("..\\"):
        stripped = stripped[3:]
    if stripped != val:
        for parent in vm_dir.resolve().parents:
            cand = parent / stripped
            if cand.exists():
                return cand.as_posix()
    return direct.as_posix()


def stage_scratch_vm(vm_dir: Path, scratch_dir: Path, disable_time_sync: bool = False) -> Path:
    """Copy 86box.cfg and nvr/ into scratch_dir and absolutize relative disk paths."""
    scratch_dir.mkdir(parents=True, exist_ok=True)
    src_cfg = vm_dir / "86box.cfg"
    if not src_cfg.is_file():
        raise FileNotFoundError(f"Missing 86box.cfg in VM directory: {vm_dir}")

    # Copy pristine NVR if present (prefer nvr_pristine if available, else nvr).
    for nvr_name in ("nvr_pristine", "nvr"):
        nvr_src = vm_dir / nvr_name
        if nvr_src.is_dir():
            shutil.copytree(nvr_src, scratch_dir / "nvr", dirs_exist_ok=True)
            break

    out_lines: List[str] = []
    in_machine = False
    saw_time_sync = False
    for raw in src_cfg.read_text(encoding="utf-8", errors="replace").splitlines():
        stripped = raw.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            if in_machine and disable_time_sync and not saw_time_sync:
                out_lines.append("time_sync = disabled")
                saw_time_sync = True
            in_machine = (stripped.lower() == "[machine]")
        if disable_time_sync and in_machine and stripped.lower().startswith("time_sync"):
            out_lines.append("time_sync = disabled")
            saw_time_sync = True
            continue
        m = CFG_PATH_KEYS.match(raw)
        if m:
            key, val = m.group(1), m.group(2)
            out_lines.append(f"{key} = {resolve_vm_asset_path(vm_dir, val)}")
        else:
            out_lines.append(raw)
    if in_machine and disable_time_sync and not saw_time_sync:
        out_lines.append("time_sync = disabled")
    (scratch_dir / "86box.cfg").write_text("\n".join(out_lines) + "\n", encoding="utf-8")
    return scratch_dir


def _apply_windows_affinity(pid: int, pin_mask: Optional[int], high_priority: bool) -> None:
    if os.name != "nt":
        return
    if pin_mask is None and not high_priority:
        return
    PROCESS_SET_INFORMATION = 0x0200
    HIGH_PRIORITY_CLASS = 0x00000080
    kernel32 = ctypes.windll.kernel32
    handle = kernel32.OpenProcess(PROCESS_SET_INFORMATION, False, pid)
    if not handle:
        return
    try:
        if pin_mask is not None:
            kernel32.SetProcessAffinityMask(handle, ctypes.c_size_t(pin_mask))
        if high_priority:
            kernel32.SetPriorityClass(handle, HIGH_PRIORITY_CLASS)
    finally:
        kernel32.CloseHandle(handle)


def run_process_silent(
    cmd: Sequence[str],
    env: Dict[str, str],
    timeout_s: float,
    pin_mask: Optional[int] = None,
    high_priority: bool = False,
    visible: bool = False,
    desktop_name: str = "86BoxBenchHidden",
) -> Tuple[int, bytes]:
    """
    Run a child process cleanly. On Windows (unless visible=True), creates an
    isolated hidden Win32 desktop via CreateDesktopW and spawns the process on
    that desktop so 86Box never opens visible windows, flashes the taskbar, or
    steals keyboard/mouse focus from the user's active desktop.
    """
    if os.name != "nt" or visible:
        proc = subprocess.Popen(
            list(cmd),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env=env,
        )
        _apply_windows_affinity(proc.pid, pin_mask, high_priority)
        try:
            stdout_bytes, _ = proc.communicate(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            proc.kill()
            rem_stdout, _ = proc.communicate()
            raise subprocess.TimeoutExpired(cmd, timeout_s, output=rem_stdout)
        return int(proc.returncode or 0), (stdout_bytes or b"")

    import ctypes.wintypes as wt

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    DESKTOP_ACCESS = 0x000F01FF
    CREATE_UNICODE_ENVIRONMENT = 0x00000400
    HIGH_PRIORITY_CLASS = 0x00000080
    WAIT_TIMEOUT = 0x00000102

    user32.CreateDesktopW.argtypes = [
        wt.LPCWSTR, wt.LPCWSTR, ctypes.c_void_p, wt.DWORD, wt.DWORD, ctypes.c_void_p
    ]
    user32.CreateDesktopW.restype = wt.HANDLE
    user32.CloseDesktop.argtypes = [wt.HANDLE]
    user32.CloseDesktop.restype = wt.BOOL

    class STARTUPINFOW(ctypes.Structure):
        _fields_ = [
            ("cb", wt.DWORD), ("lpReserved", wt.LPWSTR), ("lpDesktop", wt.LPWSTR),
            ("lpTitle", wt.LPWSTR), ("dwX", wt.DWORD), ("dwY", wt.DWORD),
            ("dwXSize", wt.DWORD), ("dwYSize", wt.DWORD), ("dwXCountChars", wt.DWORD),
            ("dwYCountChars", wt.DWORD), ("dwFillAttribute", wt.DWORD), ("dwFlags", wt.DWORD),
            ("wShowWindow", wt.WORD), ("cbReserved2", wt.WORD), ("lpReserved2", ctypes.c_void_p),
            ("hStdInput", wt.HANDLE), ("hStdOutput", wt.HANDLE), ("hStdError", wt.HANDLE),
        ]

    class PROCESS_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("hProcess", wt.HANDLE), ("hThread", wt.HANDLE),
            ("dwProcessId", wt.DWORD), ("dwThreadId", wt.DWORD),
        ]

    hdesk = user32.CreateDesktopW(desktop_name, None, None, 0, DESKTOP_ACCESS, None)
    if not hdesk:
        raise OSError(f"CreateDesktopW({desktop_name!r}) failed: err={ctypes.get_last_error()}")

    try:
        cmdline = subprocess.list2cmdline(list(cmd))
        env_block_str = "".join(f"{k}={v}\0" for k, v in env.items()) + "\0"
        env_buf = ctypes.create_unicode_buffer(env_block_str)

        si = STARTUPINFOW()
        si.cb = ctypes.sizeof(si)
        si.lpDesktop = desktop_name
        pi = PROCESS_INFORMATION()

        flags = CREATE_UNICODE_ENVIRONMENT
        if high_priority:
            flags |= HIGH_PRIORITY_CLASS

        ok = kernel32.CreateProcessW(
            None, cmdline, None, None, False, flags,
            ctypes.byref(env_buf), None, ctypes.byref(si), ctypes.byref(pi)
        )
        if not ok:
            raise OSError(f"CreateProcessW failed: err={ctypes.get_last_error()}")

        try:
            if pin_mask is not None:
                kernel32.SetProcessAffinityMask(pi.hProcess, ctypes.c_size_t(pin_mask))
            wait_ms = max(1, int(timeout_s * 1000.0))
            rc = kernel32.WaitForSingleObject(pi.hProcess, wait_ms)
            if rc == WAIT_TIMEOUT:
                kernel32.TerminateProcess(pi.hProcess, 1)
                kernel32.WaitForSingleObject(pi.hProcess, 5000)
                raise subprocess.TimeoutExpired(cmd, timeout_s, output=b"")
            exit_code = wt.DWORD(0)
            kernel32.GetExitCodeProcess(pi.hProcess, ctypes.byref(exit_code))
            return int(exit_code.value), b""
        finally:
            kernel32.CloseHandle(pi.hThread)
            kernel32.CloseHandle(pi.hProcess)
    finally:
        user32.CloseDesktop(hdesk)


def check_no_concurrent_86box() -> Optional[str]:
    """Return warning message if another 86Box instance appears to be running."""
    try:
        if os.name == "nt":
            res = subprocess.run(
                ["tasklist", "/FI", "IMAGENAME eq 86Box.exe", "/NH"],
                capture_output=True, text=True, timeout=5,
            )
            if "86Box.exe" in res.stdout:
                return "Another 86Box.exe process is currently running (use --allow-concurrent to override)."
        else:
            res = subprocess.run(["pgrep", "-x", "86Box"], capture_output=True, text=True, timeout=5)
            if res.returncode == 0 and res.stdout.strip():
                return "Another 86Box process is currently running (use --allow-concurrent to override)."
    except Exception:
        pass
    return None


def _read_log_tail(logfile: Path, stdout_bytes: Optional[bytes], max_lines: int = 25) -> str:
    text = ""
    if logfile.is_file():
        try:
            text = logfile.read_text(encoding="utf-8", errors="replace")
        except Exception:
            pass
    if stdout_bytes:
        text += "\n" + stdout_bytes.decode("utf-8", errors="replace")
    lines = [ln for ln in text.splitlines() if ln.strip()]
    if not lines:
        return "(no log output captured)"
    return "\n".join(lines[-max_lines:])


def run_single(
    exe: Path,
    arm: str,
    round_idx: int,
    seq_idx: int,
    vm_dir: Path,
    roms_dir: Path,
    run_ms: int,
    snapshot: Optional[Path],
    pin_mask: Optional[int],
    high_priority: bool,
    timeout_s: float,
    extra_args: Sequence[str],
    radeon_log: bool,
    disable_time_sync: bool = False,
    visible: bool = False,
) -> RunSample:
    with tempfile.TemporaryDirectory(prefix=f"86box_abba_{arm}_r{round_idx}_") as tmp:
        scratch = stage_scratch_vm(vm_dir, Path(tmp) / "vm", disable_time_sync=disable_time_sync)
        logfile = Path(tmp) / "86box.log"

        cmd: List[str] = [
            str(exe),
            "-P", str(scratch),
            "-R", str(roms_dir),
            "-L", str(logfile),
            "--assume_moved_vm",
            "--snapshot-overlay",
            "--fast-forward",
            "--run-ms", str(run_ms),
        ]
        if snapshot is not None:
            cmd.extend(["--snapshot-load", str(snapshot)])
        cmd.extend(extra_args)

        if os.name != "nt" and pin_mask is not None:
            cmd = ["taskset", hex(pin_mask)] + cmd

        env = os.environ.copy()
        if radeon_log:
            env["RADEON_LOG"] = "1"

        t0 = time.perf_counter()
        try:
            returncode, stdout_bytes = run_process_silent(
                cmd, env=env, timeout_s=timeout_s,
                pin_mask=pin_mask, high_priority=high_priority, visible=visible,
            )
        except subprocess.TimeoutExpired as exc:
            tail = _read_log_tail(logfile, exc.output if isinstance(exc.output, bytes) else None)
            raise RuntimeError(
                f"86Box timed out after {timeout_s:.1f}s ({arm}, round {round_idx}). Log tail:\n{tail}"
            )
        proc_wall_ms = (time.perf_counter() - t0) * 1000.0

        log_text = ""
        if logfile.is_file():
            log_text = logfile.read_text(encoding="utf-8", errors="replace")
        if stdout_bytes:
            log_text += "\n" + stdout_bytes.decode("utf-8", errors="replace")

        parsed = parse_86box_log(log_text)
        if not parsed["found"]:
            tail = _read_log_tail(logfile, stdout_bytes)
            raise RuntimeError(
                f"Missing 'snapshot: run limit reached' line in {arm} round {round_idx} "
                f"(exit={returncode}). Log tail:\n{tail}"
            )

        wall_ms = float(parsed["wall_ms"])
        if wall_ms <= 0.0:
            wall_ms = proc_wall_ms

        return RunSample(
            arm=arm,
            round_idx=round_idx,
            seq_idx=seq_idx,
            wall_ms=round(wall_ms, 3),
            proc_wall_ms=round(proc_wall_ms, 3),
            guest_ms=int(parsed["guest_ms"]),
            rate_pct=float(parsed["rate_pct"]),
            tsc=int(parsed["tsc"]),
            cs_eip=str(parsed["cs_eip"]),
            halted=int(parsed["halted"]),
            parity=str(parsed["parity"]),
            large_pages=bool(parsed["large_pages"]),
            exit_code=int(returncode),
            rad_p95_max_ms=float(parsed["rad_p95_max_ms"]),
            rad_max_ms=float(parsed["rad_max_ms"]),
        )


def build_schedule(rounds: int, order: str) -> List[Tuple[int, str]]:
    """Return list of (pair_idx, arm) in execution order."""
    sched: List[Tuple[int, str]] = []
    if order == "abba":
        for r in range(rounds):
            p0 = 2 * r
            p1 = 2 * r + 1
            sched.extend([(p0, "A"), (p0, "B"), (p1, "B"), (p1, "A")])
    elif order == "ab":
        for r in range(rounds):
            sched.extend([(r, "A"), (r, "B")])
    elif order == "sequential":
        for r in range(rounds):
            sched.append((r, "A"))
        for r in range(rounds):
            sched.append((r, "B"))
    else:
        raise ValueError(f"Unknown order: {order}")
    return sched


# ---------------------------------------------------------------------------
# Compare Two Saved Reports
# ---------------------------------------------------------------------------

def compare_reports(base_path: Path, cand_path: Path, fail_on_regression_pct: float) -> int:
    base = json.loads(base_path.read_text(encoding="utf-8"))
    cand = json.loads(cand_path.read_text(encoding="utf-8"))

    b_med = float(base["judge"]["candidate"]["median"])
    c_med = float(cand["judge"]["candidate"]["median"])
    delta_pct = ((b_med / c_med) - 1.0) * 100.0 if c_med > 0 else 0.0

    print("=== BENCHMARK REPORT COMPARISON ===")
    print(f"  Base report     : {base_path} (candidate median = {b_med:.1f} ms)")
    print(f"  New  report     : {cand_path} (candidate median = {c_med:.1f} ms)")
    print(f"  Speedup vs base : {delta_pct:+.2f}%")
    if delta_pct < -fail_on_regression_pct:
        print(f"  Result          : REGRESSION (exceeds -{fail_on_regression_pct:.1f}% threshold)")
        return 1
    print("  Result          : OK")
    return 0


# ---------------------------------------------------------------------------
# Built-in Self-Tests
# ---------------------------------------------------------------------------

def run_self_test() -> int:
    # 1. SplitMix64 determinism
    r1 = SplitMix64(12345)
    r2 = SplitMix64(12345)
    assert [r1.next_u64() for _ in range(10)] == [r2.next_u64() for _ in range(10)]

    # 2. Welch's t-test sanity: clearly separated vs identical
    p_sep = welch_t_pvalue([100.0, 101.0, 99.5, 100.5, 100.2, 99.8], [90.0, 90.5, 89.5, 90.2, 89.8, 90.1])
    assert p_sep < 1e-6, f"Expected tiny p-value, got {p_sep}"
    p_eq = welch_t_pvalue([100.0, 101.0, 99.0, 100.5, 99.5, 100.0], [100.0, 101.0, 99.0, 100.5, 99.5, 100.0])
    assert p_eq > 0.99, f"Expected p~1.0, got {p_eq}"

    # 3. Bootstrap CI & judge: FASTER
    a_fast = [1000.0, 1005.0, 998.0, 1002.0, 996.0, 1004.0]
    b_fast = [940.0, 944.0, 938.0, 941.0, 936.0, 943.0]
    j_fast = judge_paired(a_fast, b_fast, min_effect_pct=2.0)
    assert j_fast["verdict"] == "FASTER", j_fast
    assert 1.05 < j_fast["median_speedup"] < 1.08

    # 4. Judge: SLOWER
    j_slow = judge_paired(b_fast, a_fast, min_effect_pct=2.0)
    assert j_slow["verdict"] == "SLOWER", j_slow

    # 5. Judge: EQUIVALENT (within +/-2% floor)
    a_eq = [1000.0, 1002.0, 998.0, 1001.0, 999.0, 1000.5]
    b_eq = [996.0, 998.0, 995.0, 997.0, 996.5, 997.5]
    j_eq = judge_paired(a_eq, b_eq, min_effect_pct=2.0)
    assert j_eq["verdict"] == "EQUIVALENT", j_eq

    # 6. Judge: INCONCLUSIVE on noisy host
    a_noisy = [1000.0, 1250.0, 820.0, 1180.0, 900.0, 1120.0]
    b_noisy = [950.0, 1200.0, 800.0, 1140.0, 860.0, 1090.0]
    j_noisy = judge_paired(a_noisy, b_noisy, min_effect_pct=2.0)
    assert j_noisy["verdict"] == "INCONCLUSIVE" and j_noisy["reason"] == "noisy_host", j_noisy

    # 7. Judge: PARITY_FAILED and LARGE_PAGE_MISMATCH override everything
    j_par = judge_paired(a_fast, b_fast, parity_ok=False)
    assert j_par["verdict"] == "PARITY_FAILED", j_par
    j_lp = judge_paired(a_fast, b_fast, large_page_ok=False)
    assert j_lp["verdict"] == "LARGE_PAGE_MISMATCH", j_lp

    # 8. Parity evaluator: exact, partial (pre-parity baseline), differ, nondeterministic
    assert evaluate_parity({"abcd"}, {"abcd"}) == (True, "exact_match (0xabcd)")
    ok_part, note_part = evaluate_parity(set(), {"abcd"})
    assert ok_part is True and "partial_not_emitted" in note_part, (ok_part, note_part)
    ok_diff, note_diff = evaluate_parity({"1111"}, {"2222"})
    assert ok_diff is False and "DIFFER" in note_diff, (ok_diff, note_diff)
    ok_nd, note_nd = evaluate_parity({"1111", "2222"}, {"1111"})
    assert ok_nd is False and "nondeterministic" in note_nd, (ok_nd, note_nd)
    assert evaluate_parity({"1111"}, {"2222"}, no_parity=True) == (True, "skipped")

    # 9. Log parser (with parity, Radeon dt, and Large Pages)
    sample_log = (
        "Large pages: allocated 512 MB via 2 MB pages\n"
        "RADEON PERF(60v): pf=60 fl=60(sub=60) dr=412(vbh=390,vs=12) "
        "dt=16.7/21.5/33.8ms(vg=1,h=0)\n"
        "snapshot: run limit reached (5500 ms, wall=4123.4 ms, rate=133.38%, "
        "tsc=7654321098, CS:EIP=001B:00412345, halted=0, parity=0x0123456789abcdef)\n"
    )
    parsed = parse_86box_log(sample_log)
    assert parsed["found"] is True
    assert parsed["guest_ms"] == 5500
    assert abs(parsed["wall_ms"] - 4123.4) < 1e-6
    assert parsed["parity"] == "0123456789abcdef"
    assert parsed["large_pages"] is True
    assert abs(parsed["rad_p95_max_ms"] - 21.5) < 1e-6
    assert abs(parsed["rad_max_ms"] - 33.8) < 1e-6

    # 10. Schedule builder
    assert build_schedule(2, "abba") == [
        (0, "A"), (0, "B"), (1, "B"), (1, "A"),
        (2, "A"), (2, "B"), (3, "B"), (3, "A"),
    ]

    # 11. Scratch staging with --disable-time-sync & relative disk path resolution
    with tempfile.TemporaryDirectory(prefix="86box_abba_selftest_") as td:
        src_vm = Path(td) / "src_vm"
        src_vm.mkdir()
        (src_vm / "disk.vhd").write_bytes(b"")
        (src_vm / "86box.cfg").write_text(
            "[General]\nuuid = 1111-2222\n\n[Machine]\nmachine = p3bf\n\n[Hard disks]\nhdd_01_fn = disk.vhd\n",
            encoding="utf-8",
        )
        dst_vm = stage_scratch_vm(src_vm, Path(td) / "scratch_vm", disable_time_sync=True)
        cfg_txt = (dst_vm / "86box.cfg").read_text(encoding="utf-8")
        assert "time_sync = disabled" in cfg_txt, cfg_txt
        assert (src_vm / "disk.vhd").resolve().as_posix() in cfg_txt, cfg_txt

    print("bench_abba self-test: ALL 11 CHECKS PASSED")
    return 0


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------

def parse_int_auto(val: str) -> int:
    return int(val, 0)


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="ABBA interleaved benchmark harness for 86Box.")
    ap.add_argument("--self-test", action="store_true", help="Run built-in unit tests and exit")
    ap.add_argument("--compare", nargs=2, metavar=("BASE_JSON", "CAND_JSON"),
                    help="Compare two saved bench_abba JSON reports")
    ap.add_argument("--fail-on-regression", type=float, default=2.0,
                    help="Regression threshold %% for --compare (default: 2.0)")

    ap.add_argument("--baseline", type=Path, help="Baseline 86Box executable (Arm A)")
    ap.add_argument("--candidate", type=Path, help="Candidate 86Box executable (Arm B)")
    ap.add_argument("--vm", type=Path, help="Source VM directory (copied to scratch; never mutated)")
    ap.add_argument("--roms", type=Path, help="ROMs directory (-R)")
    ap.add_argument("--snapshot", type=Path, default=None, help="Optional .86snap file to load")
    ap.add_argument("--run-ms", type=int, default=5500, help="Emulated ms per run (default: 5500)")
    ap.add_argument("--rounds", type=int, default=3,
                    help="Number of ABBA blocks (each block = 2 pairs; 3 -> 6 pairs)")
    ap.add_argument("--warmup", type=int, default=1, help="Untimed warmup pairs before measurement")
    ap.add_argument("--order", choices=("abba", "ab", "sequential"), default="abba",
                    help="Run scheduling order (default: abba)")
    ap.add_argument("--pin-mask", type=parse_int_auto, default=None,
                    help="CPU affinity bitmask (e.g. 0xFFFF for P-cores)")
    ap.add_argument("--high-priority", action="store_true",
                    help="Run 86Box at HIGH_PRIORITY_CLASS on Windows")
    ap.add_argument("--timeout", type=float, default=180.0, help="Per-run timeout in seconds")
    ap.add_argument("--min-effect-pct", type=float, default=2.0,
                    help="Practical effect floor %% (default: 2.0)")
    ap.add_argument("--no-parity", action="store_true",
                    help="Skip strict parity hash comparison (for non-deterministic guests)")
    ap.add_argument("--disable-time-sync", action="store_true",
                    help="Force time_sync = disabled in scratch 86box.cfg for RTC determinism")
    ap.add_argument("--allow-concurrent", action="store_true",
                    help="Allow running even if another 86Box process is active")
    ap.add_argument("--radeon-log", action="store_true", help="Enable RADEON_LOG=1 during runs")
    ap.add_argument("--visible", action="store_true",
                    help="Show 86Box windows on the active desktop (Windows default runs on a hidden desktop)")
    ap.add_argument("--extra-arg", action="append", default=[],
                    help="Extra CLI arg passed to both arms (repeatable)")
    ap.add_argument("--baseline-arg", action="append", default=[],
                    help="Extra CLI arg passed only to baseline Arm A (repeatable)")
    ap.add_argument("--candidate-arg", action="append", default=[],
                    help="Extra CLI arg passed only to candidate Arm B (repeatable)")
    ap.add_argument("--json", type=Path, default=None, help="Write schema-1 JSON report")

    args = ap.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if args.compare:
        return compare_reports(Path(args.compare[0]), Path(args.compare[1]), args.fail_on_regression)

    if not (args.baseline and args.candidate and args.vm and args.roms):
        ap.error("--baseline, --candidate, --vm, and --roms are required (or use --self-test / --compare)")

    for label, p in (("baseline", args.baseline), ("candidate", args.candidate)):
        if not p.is_file():
            ap.error(f"{label} binary not found: {p}")
    if not args.vm.is_dir():
        ap.error(f"VM directory not found: {args.vm}")
    if not args.roms.is_dir():
        ap.error(f"ROMs directory not found: {args.roms}")
    if args.snapshot and not args.snapshot.is_file():
        ap.error(f"Snapshot file not found: {args.snapshot}")

    if not args.allow_concurrent:
        warn = check_no_concurrent_86box()
        if warn:
            print(f"ERROR: {warn}", file=sys.stderr)
            return 2

    print(f"86Box ABBA Benchmark ({args.order.upper()}, {args.rounds} blocks, warmup={args.warmup}, run_ms={args.run_ms})")
    print(f"  Arm A (baseline) : {args.baseline}")
    print(f"  Arm B (candidate): {args.candidate}")
    print(f"  VM (overlay)     : {args.vm}")
    if args.snapshot:
        print(f"  Snapshot         : {args.snapshot}")
    if args.pin_mask is not None:
        print(f"  Affinity mask    : {hex(args.pin_mask)}")

    extra_a = list(args.extra_arg) + list(args.baseline_arg)
    extra_b = list(args.extra_arg) + list(args.candidate_arg)

    # Untimed warmup pairs
    for w in range(args.warmup):
        for arm, exe, arm_args in (("A", args.baseline, extra_a), ("B", args.candidate, extra_b)):
            s = run_single(
                exe, arm, -1, w, args.vm, args.roms, args.run_ms, args.snapshot,
                args.pin_mask, args.high_priority, args.timeout, arm_args, args.radeon_log,
                disable_time_sync=args.disable_time_sync,
                visible=args.visible,
            )
            print(
                f"  [warmup {w + 1}/{args.warmup} {arm}] wall={s.wall_ms:.1f} ms "
                f"rate={s.rate_pct:.1f}% lp={'2M' if s.large_pages else '4K'} parity={s.parity or 'n/a'}"
            )

    sched = build_schedule(args.rounds, args.order)
    samples: List[RunSample] = []
    pairs_a: Dict[int, RunSample] = {}
    pairs_b: Dict[int, RunSample] = {}

    for seq_idx, (pair_idx, arm) in enumerate(sched):
        exe = args.baseline if arm == "A" else args.candidate
        arm_args = extra_a if arm == "A" else extra_b
        s = run_single(
            exe, arm, pair_idx, seq_idx, args.vm, args.roms, args.run_ms, args.snapshot,
            args.pin_mask, args.high_priority, args.timeout, arm_args, args.radeon_log,
            disable_time_sync=args.disable_time_sync,
            visible=args.visible,
        )
        samples.append(s)
        if arm == "A":
            pairs_a[pair_idx] = s
        else:
            pairs_b[pair_idx] = s
        print(
            f"  [run {seq_idx + 1:2d}/{len(sched):2d} pair={pair_idx} {arm}] "
            f"wall={s.wall_ms:7.1f} ms  rate={s.rate_pct:6.1f}%  "
            f"lp={'2M' if s.large_pages else '4K'}  "
            f"CS:EIP={s.cs_eip}  parity={s.parity or 'n/a'}"
        )

    pair_keys = sorted(set(pairs_a.keys()) & set(pairs_b.keys()))
    a_ms = [pairs_a[k].wall_ms for k in pair_keys]
    b_ms = [pairs_b[k].wall_ms for k in pair_keys]

    # Check Large Page parity across all timed runs
    lp_a = {pairs_a[k].large_pages for k in pair_keys}
    lp_b = {pairs_b[k].large_pages for k in pair_keys}
    large_page_ok = (len(lp_a) == 1 and len(lp_b) == 1 and lp_a == lp_b)

    # Check architectural parity
    parity_a = {pairs_a[k].parity for k in pair_keys if pairs_a[k].parity}
    parity_b = {pairs_b[k].parity for k in pair_keys if pairs_b[k].parity}
    parity_ok, parity_note = evaluate_parity(parity_a, parity_b, no_parity=args.no_parity)

    judge = judge_paired(
        a_ms, b_ms,
        parity_ok=parity_ok,
        large_page_ok=large_page_ok,
        min_effect_pct=args.min_effect_pct,
    )

    print("\n=== ABBA STATISTICAL VERDICT ===")
    print(f"  Parity       : {parity_note}")
    print(f"  Large Pages  : A={sorted(lp_a)} B={sorted(lp_b)} ({'OK' if large_page_ok else 'MISMATCH'})")
    print(
        f"  Arm A (base) : median {judge['baseline']['median']:.1f} ms "
        f"(±{judge['baseline']['mad']:.1f} MAD, mean {judge['baseline']['mean']:.1f} ms, "
        f"CV {judge['baseline']['cv_pct']:.2f}%)"
    )
    print(
        f"  Arm B (cand) : median {judge['candidate']['median']:.1f} ms "
        f"(±{judge['candidate']['mad']:.1f} MAD, mean {judge['candidate']['mean']:.1f} ms, "
        f"CV {judge['candidate']['cv_pct']:.2f}%)"
    )
    print(
        f"  Speedup B/A  : {judge['median_speedup']:.4f}x ({judge['pct_speedup']:+.2f}%)  "
        f"95% CI [{judge['ci95_lo']:.4f}x .. {judge['ci95_hi']:.4f}x]  "
        f"Welch p={judge['welch_p']:.5f}"
    )
    print(f"  Verdict      : {judge['verdict']} ({judge['reason']})")

    report = {
        "schema": 1,
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "machine": {
            "os": platform.platform(),
            "arch": platform.machine(),
            "cpu_count": os.cpu_count(),
            "pin_mask": hex(args.pin_mask) if args.pin_mask is not None else None,
        },
        "config": {
            "baseline": str(args.baseline),
            "candidate": str(args.candidate),
            "vm": str(args.vm),
            "snapshot": str(args.snapshot) if args.snapshot else None,
            "run_ms": args.run_ms,
            "rounds": args.rounds,
            "warmup": args.warmup,
            "order": args.order,
            "min_effect_pct": args.min_effect_pct,
        },
        "parity": {"ok": parity_ok, "note": parity_note},
        "large_pages": {"ok": large_page_ok, "a": sorted(lp_a), "b": sorted(lp_b)},
        "judge": judge,
        "samples": [dataclasses.asdict(s) for s in samples],
    }

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"  JSON saved   : {args.json}")

    if judge["verdict"] in ("PARITY_FAILED", "LARGE_PAGE_MISMATCH"):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

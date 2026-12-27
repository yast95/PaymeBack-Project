"""Opt-in diagnostic checkpoint for the user-mode aarch64 runtime.

Captures guest memory, every cooperative thread's registered context, shim
state and the Python-side Vulkan bridge inventory at a chosen point just before
a failure.  Restoration is *in-process*: host Vulkan objects owned by
vk_bridge.dll stay alive, so only guest memory and Python state are rolled back.
This makes it possible to iterate on a late-startup crash without repeating an
hour of world generation.
"""
from __future__ import annotations

import base64
import json
import struct
import time
import zlib
from pathlib import Path

from unicorn import UcError

CHUNK = 0x4_0000  # 256 KiB


def _json_default(o):
    """Encode binary buffers (pipe/FILE buffers) as tagged base64."""
    if isinstance(o, (bytes, bytearray, memoryview)):
        return {"__bytes__": base64.b64encode(bytes(o)).decode("ascii")}
    if isinstance(o, (set, frozenset)):
        return {"__set__": sorted(o)}
    # Diagnostic fallback: never abort a checkpoint save on an unexpected
    # Python object type; keep a readable marker instead.
    return {"__unsupported__": f"{o.__class__.__name__}: {o!r}"[:300]}


def _json_hook(d: dict):
    if len(d) == 1:
        if "__bytes__" in d:
            return bytearray(base64.b64decode(d["__bytes__"]))
        if "__set__" in d:
            return set(d["__set__"])
    return d


def _int_keys(d: dict) -> dict[str, object]:
    return {f"0x{k:x}" if isinstance(k, int) else str(k): v for k, v in d.items()}


def _int_keys_back(d: dict) -> dict[int, object]:
    return {int(k, 16) if isinstance(k, str) and k.startswith("0x") else k: v
            for k, v in d.items()}


def _tuple_keys(d: dict) -> list[list]:
    return [[list(k) if isinstance(k, tuple) else k, v] for k, v in d.items()]


def _tuple_keys_back(rows: list[list]) -> dict[tuple, object]:
    out = {}
    for k, v in rows:
        out[tuple(k) if isinstance(k, list) else k] = v
    return out


def _file_objs_to_json(objs: dict) -> dict:
    """Strip live host file objects (not JSON serializable) into markers."""
    out = {}
    for fd, ent in objs.items():
        key = f"0x{fd:x}" if isinstance(fd, int) else str(fd)
        if isinstance(ent, dict):
            e = dict(ent)
            host = e.get("host")
            if host is not None and not isinstance(host, (str, int, float, bool, type(None))):
                e["host"] = {"__hostfile__": getattr(host, "name", ""), "pos": e.get("pos")}
            out[key] = e
        else:
            out[key] = ent
    return out


def _file_objs_from_json(data: dict, old_objs: dict) -> dict:
    """Reattach live host file objects captured before the restore."""
    out = {}
    for key, ent in data.items():
        fd = int(key, 16) if isinstance(key, str) and key.startswith("0x") else key
        if isinstance(ent, dict) and isinstance(ent.get("host"), dict) and "__hostfile__" in ent["host"]:
            marker = ent["host"]
            old = old_objs.get(fd) if isinstance(old_objs, dict) else None
            live = old.get("host") if isinstance(old, dict) else None
            ent = dict(ent)
            ent["host"] = live
            if live is not None and marker.get("pos") is not None:
                try:
                    live.seek(marker["pos"])
                except Exception:  # noqa: BLE001
                    pass
        out[fd] = ent
    return out


def _thread_to_dict(t) -> dict:
    return {
        "tid": t.tid,
        "handle": t.handle,
        "name": t.name,
        "regs": t.regs,
        "sp": t.sp,
        "pc": t.pc,
        "nzcv": t.nzcv,
        "q": t.q,
        "tls": t.tls,
        "state": t.state,
        "wait_kind": t.wait_kind,
        "wait_obj": t.wait_obj,
        "wait_mutex": t.wait_mutex,
        "pending_ret": t.pending_ret,
        "exit_sentinel": t.exit_sentinel,
        "retval": t.retval,
        "on_exit": getattr(t.on_exit, "__name__", None),
        "join_retval_ptr": t.join_retval_ptr,
        "specific": _int_keys(t.specific),
        "looper": t.looper,
        "wake_time": t.wake_time,
        "looper_out": list(t.looper_out) if t.looper_out else None,
        "live_ctx": t.live_ctx,
    }


def _thread_from_dict(rt, thread_cls, d: dict):
    t = thread_cls(d["tid"], d["handle"], d["tls"])
    t.name = d["name"]
    t.regs = list(d["regs"])
    t.sp = d["sp"]
    t.pc = d["pc"]
    t.nzcv = d["nzcv"]
    t.q = list(d["q"])
    t.state = d["state"]
    t.wait_kind = d["wait_kind"]
    t.wait_obj = d["wait_obj"]
    t.wait_mutex = d["wait_mutex"]
    t.pending_ret = d["pending_ret"]
    t.exit_sentinel = d["exit_sentinel"]
    t.retval = d["retval"]
    t.on_exit = getattr(rt, d["on_exit"], None) if d["on_exit"] else None
    t.join_retval_ptr = d["join_retval_ptr"]
    t.specific = _int_keys_back(d["specific"])
    t.looper = d["looper"]
    t.wake_time = d["wake_time"]
    t.looper_out = tuple(d["looper_out"]) if d["looper_out"] else None
    t.live_ctx = d["live_ctx"]
    return t


def save(rt, out_dir: Path, label: str = "checkpoint") -> dict:
    """Snapshot current runtime state to out_dir; returns a summary dict."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    t0 = time.perf_counter()

    # Save the live thread's registers into its Thread object first.
    if rt.cur is not None:
        rt.save_context(rt.cur)

    mem_path = out_dir / "mem.bin.z"
    blocks: list[list[int]] = []
    total_bytes = 0
    nonzero_bytes = 0
    with open(mem_path, "wb") as fh:
        regions = []
        for begin, end, perms in rt.uc.mem_regions():
            regions.append([begin, end, perms])
            addr = begin
            while addr <= end:
                size = min(CHUNK, end - addr + 1)
                try:
                    data = bytes(rt.uc.mem_read(addr, size))
                except UcError:
                    data = b"\x00" * size
                total_bytes += size
                if any(data):
                    comp = zlib.compress(data, 1)
                    offset = fh.tell()
                    fh.write(comp)
                    blocks.append([addr, size, len(comp), offset])
                    nonzero_bytes += size
                addr += size

    threads = {str(tid): _thread_to_dict(t) for tid, t in rt.threads.items()}
    # Finished threads are removed from rt.threads but stay in rt.handles
    # (pthread_join / stale pthread_t lookups); keep them for restore.
    for t in rt.handles.values():
        if str(t.tid) not in threads:
            threads[str(t.tid)] = _thread_to_dict(t)
    handles = {f"0x{h:x}": t.tid for h, t in rt.handles.items()}
    waiters = lambda d: {f"0x{k:x}": [t.tid for t in v] for k, v in d.items()}
    vk = {}
    if getattr(rt, "vk_bridge", None) is not None:
        b = rt.vk_bridge
        for key in ("native", "available", "instance", "physical_devices",
                    "surfaces", "hwnd", "hinstance", "host_api_version",
                    "host_layers", "host_instance_exts", "call_names",
                    "unknown_names"):
            vk[key] = getattr(b, key, None)

    state = {
        "label": label,
        "created": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "base": rt.base,
        "regions": regions,
        "memory_blocks": blocks,
        "memory_file": mem_path.name,
        "threads": threads,
        "live_tids": sorted(rt.threads),
        "cur_tid": rt.cur.tid if rt.cur else None,
        "handles": handles,
        "next_tid": rt.next_tid,
        "next_handle": rt.next_handle,
        "free_tids": list(rt.free_tids),
        "last_tid": rt.last_tid,
        "scalars": {
            k: getattr(rt, k) for k in (
                "heap_ptr", "heap_alloc_count", "heap_free_count", "heap_live",
                "heap_max_live", "fake_ptr", "next_fd", "next_token",
                "_rand_state", "_rand_fptr", "_rand_rptr", "_yield_enabled",
                "_yield_tick", "ga_handle", "input_log_count",
                "input_event_count", "_sl_ready", "_sl_play_state",
            )
        },
        "dicts": {
            "alloc_sizes": _int_keys(rt.alloc_sizes),
            "_blk_sizes": _int_keys(rt._blk_sizes),
            "_free_set": [f"0x{v:x}" for v in rt._free_set],
            "_free_sorted": [[f"0x{a:x}", s] for s, a in rt._free_sorted],
            "_blk_addrs": [f"0x{v:x}" for v in rt._blk_addrs],
            "data_imports": rt.data_imports,
            "thunks": [list(x) for x in rt.thunks],
            "thunk_index": _tuple_keys(rt.thunk_index),
            "dlsym_cache": rt.dlsym_cache,
            "files": _int_keys(rt.files),
            "file_objs": _file_objs_to_json(rt.file_objs),
            "jstrings": _int_keys(rt.jstrings),
            "jni_counts": rt.jni_counts,
            "sl_counts": rt.sl_counts,
            "jni_method_info": _int_keys(rt.jni_method_info),
            "import_counts": rt.import_counts,
            "unimpl": sorted(rt.unimpl),
            "_sort_jobs": _int_keys(rt._sort_jobs),
            "class_tokens": rt.class_tokens,
            "java_natives": _int_keys(rt.java_natives),
            "java_objects": _int_keys(rt.java_objects),
            "java_obj_class": _int_keys(rt.java_obj_class),
            "jni_method_ids": _tuple_keys(rt.jni_method_ids),
            "jni_method_cls": _int_keys(rt.jni_method_cls),
            "java_ret_override": rt.java_ret_override,
            "key_events": rt.key_events,
            "mutex_owner": _int_keys(rt.mutex_owner),
            "mutex_count": _int_keys(rt.mutex_count),
            "mutex_waiters": waiters(rt.mutex_waiters),
            "rwlock_owner": _int_keys(rt.rwlock_owner),
            "rwlock_waiters": waiters(rt.rwlock_waiters),
            "barrier_limit": _int_keys(rt.barrier_limit),
            "barrier_waiters": waiters(rt.barrier_waiters),
            "cond_waiters": waiters(rt.cond_waiters),
            "join_waiters": waiters(rt.join_waiters),
            "once_waiters": waiters(rt.once_waiters),
            "sem_state": _int_keys(rt.sem_state),
            "sem_waiters": waiters(rt.sem_waiters),
            "loopers": _int_keys(rt.loopers),
            "_probe_counts": _int_keys(rt._probe_counts),
        },
        "native_stubs": rt.native_stubs,
        "_native_slow_slots": rt._native_slow_slots,
        "_yield_bodies": rt._yield_bodies,
        "vk_bridge": vk,
        "summary": {
            "regions": len(regions),
            "mapped_bytes": total_bytes,
            "nonzero_bytes": nonzero_bytes,
            "compressed_bytes": mem_path.stat().st_size,
            "threads": len(threads),
            "save_s": round(time.perf_counter() - t0, 3),
        },
    }
    with open(out_dir / "state.json", "w", encoding="utf-8") as fh:
        json.dump(state, fh, indent=1, default=_json_default)
    return state["summary"]


def restore(rt, in_dir: Path) -> dict:
    """Roll back guest memory and Python state in the current process."""
    in_dir = Path(in_dir)
    t0 = time.perf_counter()
    with open(in_dir / "state.json", encoding="utf-8") as fh:
        state = json.load(fh, object_hook=_json_hook)

    # Zero mapped memory, then replay the saved non-zero chunks.
    with open(in_dir / state["memory_file"], "rb") as fh:
        for begin, end, _perms in state["regions"]:
            addr = begin
            while addr <= end:
                rt.uc.mem_write(addr, b"\x00" * min(CHUNK, end - addr + 1))
                addr += CHUNK
        for addr, size, clen, offset in state["memory_blocks"]:
            fh.seek(offset)
            rt.uc.mem_write(addr, zlib.decompress(fh.read(clen)))

    for k, v in state["scalars"].items():
        setattr(rt, k, v)

    thread_cls = type(rt.cur) if rt.cur is not None else None
    if thread_cls is None:
        from a64runtime import Thread
        thread_cls = Thread
    all_threads = {int(tid): _thread_from_dict(rt, thread_cls, d)
                   for tid, d in state["threads"].items()}
    live_tids = state.get("live_tids")
    if live_tids is None:
        live_tids = sorted(all_threads)
    rt.threads = {tid: all_threads[tid] for tid in live_tids}
    rt.handles = {int(h, 16): all_threads[tid]
                  for h, tid in state["handles"].items()}
    rt.cur = all_threads[state["cur_tid"]] if state["cur_tid"] is not None else None
    rt.next_tid = state["next_tid"]
    rt.next_handle = state["next_handle"]
    rt.free_tids = list(state["free_tids"])
    rt.last_tid = state["last_tid"]

    d = state["dicts"]
    rt.alloc_sizes = _int_keys_back(d["alloc_sizes"])
    rt._blk_sizes = _int_keys_back(d["_blk_sizes"])
    rt._free_set = {int(v, 16) for v in d["_free_set"]}
    rt._free_sorted = [(int(s), int(a, 16)) for a, s in d["_free_sorted"]]
    rt._blk_addrs = [int(v, 16) for v in d["_blk_addrs"]]
    rt.data_imports = dict(d["data_imports"])
    rt.thunks = [tuple(x) for x in d["thunks"]]
    rt.thunk_index = _tuple_keys_back(d["thunk_index"])
    rt.dlsym_cache = dict(d["dlsym_cache"])
    old_file_objs = rt.file_objs
    rt.files = _int_keys_back(d["files"])
    rt.file_objs = _file_objs_from_json(d["file_objs"], old_file_objs)
    rt.jstrings = _int_keys_back(d["jstrings"])
    rt.jni_counts = dict(d["jni_counts"])
    rt.sl_counts = dict(d["sl_counts"])
    rt.jni_method_info = _int_keys_back(d["jni_method_info"])
    rt.import_counts = dict(d["import_counts"])
    rt.unimpl = set(d["unimpl"])
    rt._sort_jobs = _int_keys_back(d["_sort_jobs"])
    rt.class_tokens = dict(d["class_tokens"])
    rt.java_natives = _int_keys_back(d["java_natives"])
    rt.java_objects = _int_keys_back(d["java_objects"])
    rt.java_obj_class = _int_keys_back(d["java_obj_class"])
    rt.jni_method_ids = _tuple_keys_back(d["jni_method_ids"])
    rt.jni_method_cls = _int_keys_back(d["jni_method_cls"])
    rt.java_ret_override = dict(d["java_ret_override"])
    rt.key_events = [dict(x) for x in d["key_events"]]
    rt.mutex_owner = _int_keys_back(d["mutex_owner"])
    rt.mutex_count = _int_keys_back(d["mutex_count"])
    rt.mutex_waiters = {int(k, 16): [all_threads[t] for t in v]
                        for k, v in d["mutex_waiters"].items()}
    rt.rwlock_owner = _int_keys_back(d["rwlock_owner"])
    rt.rwlock_waiters = {int(k, 16): [all_threads[t] for t in v]
                         for k, v in d["rwlock_waiters"].items()}
    rt.barrier_limit = _int_keys_back(d["barrier_limit"])
    rt.barrier_waiters = {int(k, 16): [all_threads[t] for t in v]
                          for k, v in d["barrier_waiters"].items()}
    rt.cond_waiters = {int(k, 16): [all_threads[t] for t in v]
                       for k, v in d["cond_waiters"].items()}
    rt.join_waiters = {int(k, 16): [all_threads[t] for t in v]
                       for k, v in d["join_waiters"].items()}
    rt.once_waiters = {int(k, 16): [all_threads[t] for t in v]
                       for k, v in d["once_waiters"].items()}
    rt.sem_state = _int_keys_back(d["sem_state"])
    rt.sem_waiters = {int(k, 16): [all_threads[t] for t in v]
                      for k, v in d["sem_waiters"].items()}
    rt.loopers = _int_keys_back(d["loopers"])
    rt._probe_counts = _int_keys_back(d["_probe_counts"])
    rt.native_stubs = dict(state["native_stubs"])
    rt._native_slow_slots = dict(state["_native_slow_slots"])
    rt._yield_bodies = dict(state["_yield_bodies"])

    if getattr(rt, "vk_bridge", None) is not None and state["vk_bridge"]:
        for k, v in state["vk_bridge"].items():
            if k in ("call_names", "unknown_names"):
                setattr(rt.vk_bridge, k, set(v) if isinstance(v, list) else v)
            else:
                setattr(rt.vk_bridge, k, v)

    if rt.cur is not None:
        rt.restore_context(rt.cur)
    return {"restore_s": round(time.perf_counter() - t0, 3),
            "threads": len(rt.threads), "regions": len(state["regions"])}

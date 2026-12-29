"""Kitty watcher: one shared zmx-backed layout mirrored across all kitty-zmx OS windows.

Every OS window in the kitty-zmx --single-instance group mirrors one canonical layout
(tabs, split trees, biases, titles) while keeping focus, zoom (stack), and scrollback
per view. Explicit pane/tab closes kill zmx sessions; shell exits drop them from the
layout; OS-window closes and quits (including gaming-mode SIGTERM) detach cleanly and
persist the layout. Active only when KITTY_ZMX_NONCE is set by kitty-zmx.
"""

from __future__ import annotations

import json
import os
import shlex
import shutil
import socket
import subprocess
import time
from collections import Counter
from collections.abc import Iterable
from pathlib import Path
from typing import Any, NamedTuple

from kitty.boss import Boss
from kitty.fast_data_types import add_timer, get_boss
from kitty.layout.splits import Pair, SplitsLayoutOpts
from kitty.utils import log_error, path_from_osc7_url
from kitty.window import Window

ZMX_BIN = (
    "/usr/bin/zmx"
    if os.access("/usr/bin/zmx", os.X_OK)
    else str(Path.home() / ".local" / "bin" / "zmx")
    if os.access(Path.home() / ".local" / "bin" / "zmx", os.X_OK)
    else (shutil.which("zmx") or "/usr/bin/zmx")
)
ACTIVE = bool(os.environ.get("KITTY_ZMX_NONCE"))
DEBUG = os.environ.get("KITTY_ZMX_DEBUG") == "1"

_STATE_HOME = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local" / "state")
SESSION_FILE = Path(os.environ.get("KITTY_ZMX_SESSION_FILE") or _STATE_HOME / "kitty" / "zmx-layout.kitty-session")
ZMX_DIR = Path(os.environ.get("ZMX_DIR") or Path(os.environ.get("XDG_RUNTIME_DIR") or "/tmp") / "zmx")
ZMX_LOG_DIR = _STATE_HOME / "zmx" / "logs"
_HOST = socket.gethostname()

SYNC_DELAY = 0.03
RETRY_DELAY = 0.15
CONVERGE_TIMEOUT = 3.0
GC_DELAY = 2.5
GC_POLL = 0.05
GC_MIN_AGE = 5

# Split tree: (horizontal, bias, one, two) | session_name | None
PairNode = Any


class TabCanon(NamedTuple):
    name: str
    sessions: tuple[str, ...]
    pairs: PairNode
    opts: tuple[tuple[str, str], ...]
    titles: tuple[tuple[str, str], ...]


Canon = tuple[TabCanon, ...]

_model: Canon | None = None
_seen: dict[int, Canon] = {}          # os_window_id -> last converged canon
_converging: dict[int, float] = {}    # os_window_id -> deadline
_closing: set[int] = set()            # window.ids marked for close by sync
_no_kill: set[int] = set()            # window.ids whose close must not kill zmx
_dead: set[str] = set()               # sessions explicitly closed or exited
_known: set[str] = set()              # all managed sessions observed by this instance
_flushed: set[int] = set()            # os_window_ids already flushed on close (0 = quit)
_last_user_view = 0
_syncing = False
_timer_pending = False
_gc_pending = False
_gc_retries = 0
_gc_proc: subprocess.Popen[str] | None = None


def session_of(w: Window) -> str:
    """Return the zmx session attached to window w; matches zmx-shell's naming."""
    child = getattr(w, "child", None)
    if child is None:
        return ""
    argv = getattr(child, "unmodified_argv", None) or getattr(child, "argv", None) or ()
    if not argv or os.path.basename(argv[0]) != "zmx-shell":
        return ""
    env = getattr(child, "final_env", None) or {}
    if s := env.get("KITTY_ZMX_SESSION"):
        return s
    nonce, wid = env.get("KITTY_ZMX_NONCE"), env.get("KITTY_WINDOW_ID")
    return f"{env.get('KITTY_ZMX_PREFIX') or 'k-'}{nonce}-{wid}" if (nonce and wid) else ""


def _cwd_of(w: Window) -> str:
    """Read local CWD directly from Kitty's in-memory OSC 7 state (zero /proc I/O)."""
    url = getattr(getattr(w, "screen", None), "last_reported_cwd", "") or ""
    if url:
        host = url.partition("://")[2].partition("/")[0] if "://" in url else ""
        if not host or host == _HOST:
            if path := path_from_osc7_url(url):
                return path
    return getattr(getattr(w, "child", None), "cwd", "") or ""


def _group_session(g: Any) -> str:
    for w in g:
        if w.id not in _closing and (s := session_of(w)):
            return s
    return ""


def _managed_windows(tab: Any) -> list[tuple[str, Window]]:
    return [(s, w) for w in tab if w.id not in _closing and (s := session_of(w))]


def _sessions(canon: Canon | None) -> set[str]:
    return {s for t in canon or () for s in t.sessions}


# --- canonical layout & direct Splits Pair tree ----------------------------------------


def _splits_layout(tab: Any, create: bool = False) -> Any:
    if tab.current_layout.name == "splits":
        return tab.current_layout
    lo = tab._used_layouts.get("splits")
    if lo is None and create and "splits" in tab.enabled_layouts:
        lo = tab.create_layout_object("splits")
        tab._used_layouts["splits"] = lo
    return lo


def _prune_pair(node: Pair | int | None, gsess: dict[int, str]) -> PairNode:
    if node is None:
        return None
    if isinstance(node, int):
        return gsess.get(node)
    one, two = _prune_pair(node.one, gsess), _prune_pair(node.two, gsess)
    if one is None or two is None:
        return one if two is None else two
    return (bool(node.horizontal), round(float(node.bias), 4), one, two)


def _without(node: PairNode, dead: set[str]) -> PairNode:
    if node is None or isinstance(node, str):
        return None if node in dead else node
    h, b, one, two = node
    one, two = _without(one, dead), _without(two, dead)
    if one is None or two is None:
        return one if two is None else two
    return (h, b, one, two)


def _build_pair(node: PairNode, id_of: dict[str, int], is_root: bool = False) -> Any:
    if isinstance(node, tuple):
        h, b, one, two = node
        p = Pair(horizontal=h)
        p.bias = b
        p.one = _build_pair(one, id_of)
        p.two = _build_pair(two, id_of)
        return p
    leaf = id_of.get(node) if isinstance(node, str) else None
    if not is_root:
        return leaf
    root = Pair()
    root.one = leaf
    return root


def tab_canon(tab: Any) -> TabCanon | None:
    gsess: dict[int, str] = {}
    seen: set[str] = set()
    order: list[str] = []
    for g in tab.windows.groups:
        if (s := _group_session(g)) and s not in seen:
            gsess[g.id] = s
            seen.add(s)
            order.append(s)
    if not order:
        return None
    titles = {s: w.override_title for s, w in _managed_windows(tab) if w.override_title}
    lo = _splits_layout(tab)
    return TabCanon(
        name=tab.name or "",
        sessions=tuple(order),
        pairs=_prune_pair(lo.pairs_root, gsess) if lo is not None else None,
        opts=tuple(sorted(lo.layout_opts.serialized().items())) if lo is not None else (),
        titles=tuple(sorted(titles.items())),
    )


def view_canon(tm: Any) -> Canon:
    return tuple(c for tab in tm.tabs if (c := tab_canon(tab)) is not None)


# --- reconciling a view ----------------------------------------------------------------


def _close(w: Window, session: str) -> None:
    _closing.add(w.id)
    _no_kill.add(w.id)
    if session:
        _known.add(session)
    get_boss().mark_window_for_close(w)


def _launch_into(tab: Any, session: str) -> None:
    from kitty.launch import launch, parse_launch_args

    spec = parse_launch_args(["--type=window", "--keep-focus", f"--env=KITTY_ZMX_SESSION={session}"])
    launch(get_boss(), spec.opts, spec.args, target_tab=tab, force_target_tab=True)


def _apply_layout(tab: Any, ct: TabCanon) -> None:
    if ct.pairs is None or (lo := _splits_layout(tab, create=True)) is None:
        return
    by_session: dict[str, Any] = {}
    unmanaged: list[Any] = []
    for g in tab.windows.groups:
        if any(w.id in _closing for w in g):
            return
        if not (s := _group_session(g)):
            unmanaged.append(g)
        elif s in by_session:
            return
        else:
            by_session[s] = g
    if len(by_session) != len(ct.sessions) or any(s not in by_session for s in ct.sessions):
        return

    lo.pairs_root = _build_pair(ct.pairs, {s: g.id for s, g in by_session.items()}, is_root=True)
    if ct.opts and tuple(sorted(lo.layout_opts.serialized().items())) != ct.opts:
        lo.layout_opts = SplitsLayoutOpts(dict(ct.opts))
    if lo is tab.current_layout:
        active_group = tab.windows.active_main_group
        tab.windows.groups = [by_session[s] for s in ct.sessions] + unmanaged
        if active_group is not None:
            for i, g in enumerate(tab.windows.groups):
                if g is active_group:
                    tab.windows._active_group_idx = i
                    break
    tab.relayout()


def _reconcile_tab(tab: Any, ct: TabCanon) -> None:
    want = set(ct.sessions)
    present: dict[str, Window] = {}
    for s, w in _managed_windows(tab):
        if s not in want or s in present:
            _close(w, s)
        else:
            present[s] = w
    active = tab.active_window
    for s in ct.sessions:
        if s not in present:
            _launch_into(tab, s)
    if active is not None and active.id not in _closing and active in tab and tab.active_window is not active:
        tab.set_active_window(active)
    if tab.name != ct.name:
        tab.set_title(ct.name)
    titles = dict(ct.titles)
    for s, w in _managed_windows(tab):
        title = titles.get(s)
        if (w.override_title or None) != title:
            w.set_title(title)
    _apply_layout(tab, ct)


def reconcile(tm: Any, model: Canon, boss: Boss) -> None:
    owner = {s: i for i, t in enumerate(model) for s in t.sessions}
    matched: dict[int, Any] = {}
    prev_active = tm.active_tab
    with boss.suppress_focus_change_events():
        for tab in list(tm.tabs):
            if not (wins := _managed_windows(tab)):
                continue
            idxs = [owner[s] for s, _ in wins if s in owner]
            idx = Counter(idxs).most_common(1)[0][0] if idxs else None
            if idx is None or idx in matched:
                for s, w in wins:
                    _close(w, s)
            else:
                matched[idx] = tab
        for i, ct in enumerate(model):
            tab = matched.get(i) or tm.new_tab(empty_tab=True)
            matched[i] = tab
            _reconcile_tab(tab, ct)
        tm.apply_tab_ordering([matched[i].id for i in range(len(model))])
        if prev_active is not None and prev_active in tm.tabs and tm.active_tab is not prev_active:
            tm.set_active_tab(prev_active)
        tm.mark_tab_bar_dirty()


# --- persistence, reaping & moved-tab rescue -------------------------------------------


def _unlink_logs(sessions: list[str]) -> None:
    for s in sessions:
        try:
            (ZMX_LOG_DIR / f"{s}.log").unlink(missing_ok=True)
        except OSError:
            pass


def _kill(sessions: list[str]) -> None:
    if sessions and os.path.exists(ZMX_BIN):
        subprocess.Popen([ZMX_BIN, "kill", *sessions], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        _unlink_logs(sessions)


def _rescue_moved_tabs(new: Canon, old: Canon, canons: dict[int, Canon], src: int) -> Canon:
    present, before = _sessions(new), _sessions(old)
    rescued: list[TabCanon] = []
    for osw, canon in canons.items():
        if osw == src:
            continue
        for t in canon:
            ss = set(t.sessions)
            if ss and ss.isdisjoint(present) and ss <= before and not (ss & _dead):
                if all((ZMX_DIR / s).exists() for s in ss):
                    rescued.append(t)
                    present |= ss
    return new + tuple(rescued) if rescued else new


def write_session_file(windows: Iterable[Window] = ()) -> None:
    if not _model:
        SESSION_FILE.unlink(missing_ok=True)
        return
    cwds = {s: c for w in windows if w.id not in _closing and (s := session_of(w)) and (c := _cwd_of(w))}
    lines: list[str] = []
    for t in _model:
        ids = {s: i + 1 for i, s in enumerate(t.sessions)}
        lines += ["", f"new_tab {t.name}".rstrip(), "layout splits"]
        if t.pairs is not None:
            state = {
                "class": "Splits",
                "opts": dict(t.opts),
                "pairs": _build_pair(t.pairs, ids, is_root=True).serialize(),
                "all_windows": {
                    "active_group_idx": 0,
                    "active_group_history": [],
                    "window_groups": [{"id": i, "window_ids": [i]} for i in ids.values()],
                },
            }
            lines.append(f"set_layout_state {json.dumps(state)}")
        titles = dict(t.titles)
        for s, i in ids.items():
            parts = ["kitty-unserialize-data=" + json.dumps({"id": i}), f"--env=KITTY_ZMX_SESSION={s}"]
            if cwd := cwds.get(s):
                parts.append(f"--cwd={cwd}")
            if title := titles.get(s):
                parts.append(f"--title={title}")
            lines.append("launch " + shlex.join(parts))
    SESSION_FILE.parent.mkdir(parents=True, exist_ok=True)
    tmp = SESSION_FILE.with_suffix(".tmp")
    tmp.write_text("\n".join(lines).strip() + "\n", encoding="utf-8")
    tmp.replace(SESSION_FILE)


def _gc(timer_id: int | None = None) -> None:
    """Non-blocking orphan GC: spawns `zmx list` and polls until done so UI never stalls."""
    global _gc_pending, _gc_proc, _gc_retries
    _gc_pending = False
    boss = get_boss()
    live = {s for w in boss.all_windows if (s := session_of(w))}
    candidates = _known - live - _sessions(_model)

    if _gc_proc is None:
        if not candidates or not os.path.exists(ZMX_BIN):
            return
        try:
            _gc_proc = subprocess.Popen([ZMX_BIN, "list"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
            add_timer(_gc, GC_POLL, False)
        except OSError:
            _gc_proc = None
        return

    if _gc_proc.poll() is None:
        add_timer(_gc, GC_POLL, False)
        return

    proc, _gc_proc = _gc_proc, None
    out = proc.stdout.read() if proc.stdout else ""
    if proc.stdout:
        proc.stdout.close()
    if proc.returncode != 0 or not candidates:
        return

    now = time.time()
    seen_in_zmx: set[str] = set()
    reap: list[str] = []
    still_busy = False
    for line in out.splitlines():
        r = dict(kv.split("=", 1) for kv in line.lstrip("→ ").split("\t") if "=" in kv)
        if (name := r.get("name", "")) not in candidates:
            continue
        seen_in_zmx.add(name)
        try:
            if int(r.get("clients", "1")) == 0 and now - int(r.get("created", now)) > GC_MIN_AGE:
                reap.append(name)
            else:
                still_busy = True
        except ValueError:
            pass

    if gone := list(candidates - seen_in_zmx):
        _known.difference_update(gone)
        _unlink_logs(gone)
    if reap:
        if DEBUG:
            log_error("[zmx_sync] reaping orphaned sessions", reap)
        _kill(reap)
        _known.difference_update(reap)
    if still_busy and _gc_retries < 5:
        _gc_retries += 1
        _schedule_gc()


def _schedule_gc() -> None:
    global _gc_pending
    if not _gc_pending and _gc_proc is None:
        _gc_pending = True
        add_timer(_gc, GC_DELAY, False)


def _set_model(canon: Canon, boss: Boss) -> None:
    global _model, _gc_retries
    _model = canon
    _known.update(_sessions(canon))
    write_session_file(boss.all_windows)
    if _known - _sessions(canon):
        _gc_retries = 0
        _schedule_gc()


# --- sync loop & watcher entry points --------------------------------------------------


def _pick(candidates: list[int], boss: Boss) -> int:
    if _last_user_view in candidates:
        return _last_user_view
    if (aw := boss.active_window) is not None and aw.os_window_id in candidates:
        return aw.os_window_id
    return candidates[0]


def _tick(timer_id: int | None = None) -> None:
    global _timer_pending, _syncing, _model
    _timer_pending = False
    if _syncing:
        return
    boss = get_boss()
    canons: dict[int, Canon] = {}
    views: dict[int, Any] = {}
    for osw, tm in boss.os_window_map.items():
        if c := view_canon(tm):
            views[osw] = tm
            canons[osw] = c
    for d in (_seen, _converging):
        for osw in tuple(d):
            if osw not in views:
                del d[osw]
    _flushed.intersection_update(views)

    if not views:
        if _model and (lost := _sessions(_model) & _dead):
            _model = tuple(
                t._replace(
                    sessions=tuple(s for s in t.sessions if s not in lost),
                    pairs=_without(t.pairs, lost),
                    titles=tuple((s, v) for s, v in t.titles if s not in lost),
                )
                for t in _model
                if any(s not in lost for s in t.sessions)
            )
            _dead.difference_update(lost)
            write_session_file()
        return

    all_live = {s for c in canons.values() for t in c for s in t.sessions}
    _known.update(all_live)
    _dead.intersection_update(_sessions(_model) | all_live)

    now = time.monotonic()
    for osw, deadline in tuple(_converging.items()):
        if canons[osw] == _model or now > deadline:
            if canons[osw] != _model:
                log_error(f"[zmx_sync] OS window {osw} did not converge; leaving it as is")
            del _converging[osw]
            _seen[osw] = canons[osw]

    targets: list[int] = []
    if _model is None:
        src = _pick(list(views), boss)
        _set_model(canons[src], boss)
        _seen[src] = canons[src]
        targets = [osw for osw in views if osw != src]
    else:
        changed = [osw for osw in views if osw in _seen and osw not in _converging and canons[osw] != _seen[osw] and canons[osw] != _model]
        if changed:
            src = _pick(changed, boss)
            new = _rescue_moved_tabs(canons[src], _model, canons, src)
            if DEBUG:
                log_error("[zmx_sync] model from view", src, "->", new)
            _set_model(new, boss)
            targets = [osw for osw in views if osw != src or new != canons[src]]
        targets += [osw for osw in views if osw not in targets and canons[osw] != _model and (osw not in _seen or osw in _converging)]

    for osw in views:
        if osw not in targets and osw not in _converging:
            _seen[osw] = canons[osw]

    if targets and _model is not None:
        _syncing = True
        try:
            for osw in targets:
                try:
                    reconcile(views[osw], _model, boss)
                except Exception:
                    import traceback

                    log_error("[zmx_sync] reconcile failed:\n" + traceback.format_exc())
        finally:
            _syncing = False
        for osw in targets:
            after = view_canon(views[osw])
            if after == _model:
                _converging.pop(osw, None)
                _seen[osw] = after
            else:
                _converging.setdefault(osw, now + CONVERGE_TIMEOUT)

    if _converging:
        _schedule(RETRY_DELAY)


def _schedule(delay: float = SYNC_DELAY) -> None:
    global _timer_pending
    if ACTIVE and not _timer_pending and not _syncing:
        _timer_pending = True
        add_timer(_tick, delay, False)


def _flush_on_close(boss: Boss, window: Window, is_quit: bool) -> None:
    """Persist once per closing OS window or quit, flushing any pending (<30 ms) edit."""
    global _model
    key = 0 if is_quit else window.os_window_id
    if key in _flushed:
        return
    _flushed.add(key)

    tab = window.tabref() if hasattr(window, "tabref") else None
    closing_tm = tab.tab_manager_ref() if tab is not None else None
    if _timer_pending:
        if is_quit:
            changed = {
                o: c
                for o, tm in boss.os_window_map.items()
                if o in _seen and o not in _converging and (c := view_canon(tm)) and c != _seen[o]
            }
            if changed:
                _model = changed[_pick(list(changed), boss)]
        elif key in _seen and key not in _converging and closing_tm is not None:
            if (c := view_canon(closing_tm)) and c != _seen[key]:
                _model = c
    if _model:
        # Include closing_tm's windows since Kitty pops os_window_map before tm.destroy().
        wins = list(boss.all_windows)
        if closing_tm is not None:
            wins.extend(w for t in closing_tm.tabs for w in t)
        write_session_file(wins)


def on_load(boss: Boss, data: dict[str, Any]) -> None:
    _schedule()


def on_resize(boss: Boss, window: Window, data: dict[str, Any]) -> None:
    _schedule()


def on_tab_bar_dirty(boss: Boss, window: Window, data: dict[str, Any]) -> None:
    _schedule()


def on_title_change(boss: Boss, window: Window, data: dict[str, Any]) -> None:
    if not data.get("from_child"):
        _schedule()


def on_focus_change(boss: Boss, window: Window, data: dict[str, Any]) -> None:
    global _last_user_view
    if ACTIVE and not _syncing and data.get("focused"):
        _last_user_view = window.os_window_id
        if window.os_window_id not in _seen:
            _schedule()


def on_close(boss: Boss, window: Window, data: dict[str, Any]) -> None:
    if not ACTIVE:
        return
    session = session_of(window)
    reason, cause = data.get("reason"), data.get("cause")
    if window.id in _no_kill:
        _no_kill.discard(window.id)
    elif session and reason == "window" and cause in ("closed", "program_exit"):
        _dead.add(session)
        if cause == "closed":
            _kill([session])
    elif reason in ("os_window", "quit"):
        _flush_on_close(boss, window, is_quit=(reason == "quit"))

    _closing.discard(window.id)
    if reason != "quit":
        _schedule()


def on_quit(boss: Boss, window: Window, data: dict[str, Any]) -> None:
    if ACTIVE and data.get("confirmed", True):
        _flush_on_close(boss, window, is_quit=True)

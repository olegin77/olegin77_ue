# Console/Python bridge for driving a live UE editor session from outside (Claude Code studio).
# Launch: UnrealEditor.exe <proj> -ExecCmds="py D:/Unreal_claude/wairld_5.8/Tools/console_bridge.py"
# Protocol: append lines to D:/Unreal_claude/_bridge/queue.txt
#   <console command>      -> executed via unreal.SystemLibrary.execute_console_command
#   py:<python statement>  -> exec() in a persistent globals dict (multi-line via py:exec("...") or \n escapes)
# Results/acks appended to D:/Unreal_claude/_bridge/bridge_log.txt. The queue file is deleted after reading.
# Rationale: the native 5.8 MCP toolsets expose no console execution; this closes that gap without C++.

import os
import time
import traceback

import unreal

BRIDGE_DIR = r"D:\Unreal_claude\_bridge"
QUEUE = os.path.join(BRIDGE_DIR, "queue.txt")
LOG = os.path.join(BRIDGE_DIR, "bridge_log.txt")
POLL_SECONDS = 1.0

_state = {"last_poll": 0.0, "globals": {"unreal": unreal}}


def _log(msg):
    try:
        with open(LOG, "a", encoding="utf-8") as f:
            f.write("[%s] %s\n" % (time.strftime("%H:%M:%S"), msg))
    except Exception:
        pass
    unreal.log("CONSOLE_BRIDGE: %s" % msg)


def _exec_world():
    # Prefer the PIE game world so console commands hit the running game; fall back to the editor world.
    try:
        les = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
        w = les.get_game_world()
        if w:
            return w
        return les.get_editor_world()
    except Exception:
        return None


def _run_line(line):
    line = line.strip()
    if not line or line.startswith("#"):
        return
    if line.startswith("py:"):
        code = line[3:]
        exec(compile(code, "<bridge>", "exec"), _state["globals"])
        _log("PY OK: %s" % code[:200])
    else:
        unreal.SystemLibrary.execute_console_command(_exec_world(), line)
        _log("CMD OK: %s" % line)


def _tick(_delta):
    now = time.time()
    if now - _state["last_poll"] < POLL_SECONDS:
        return
    _state["last_poll"] = now
    if not os.path.isfile(QUEUE):
        return
    try:
        with open(QUEUE, "r", encoding="utf-8-sig") as f:
            lines = f.readlines()
        os.remove(QUEUE)
    except Exception as e:
        _log("QUEUE READ FAIL: %r" % e)
        return
    for line in lines:
        try:
            _run_line(line)
        except Exception:
            _log("FAIL: %s\n%s" % (line.strip()[:200], traceback.format_exc()))


os.makedirs(BRIDGE_DIR, exist_ok=True)
unreal.register_slate_post_tick_callback(_tick)
_log("up (poll %.1fs, queue=%s)" % (POLL_SECONDS, QUEUE))

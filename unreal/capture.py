"""Runs inside the Unreal editor: takes one screenshot per view of a plan written by `envgen.views`.

The editor is started with the built map and `-ExecutePythonScript=<this file>`. The plan and the output directory
come from the environment (ENVGEN_CAPTURE_PLAN, ENVGEN_CAPTURE_OUT). Each view's camera is put at its height above
the ground found by a trace, the scene is left to settle, and a game-view screenshot is written with a small
record of where the camera actually was. `complete.json` is written last; `error.txt` on any failure.
"""

import json
import os
import time
import traceback
from pathlib import Path

import unreal

plan = json.loads(Path(os.environ["ENVGEN_CAPTURE_PLAN"]).read_text())
out = Path(os.environ["ENVGEN_CAPTURE_OUT"])
out.mkdir(parents=True, exist_ok=True)
SETTLE_S = float(os.environ.get("ENVGEN_CAPTURE_SETTLE", "6"))
FIRST_S = 25.0

unreal.EditorPythonScripting.set_keep_python_script_alive(True)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
not_ground = [actor for actor in actors.get_all_level_actors() if "Landscape" not in actor.get_class().get_name()]
camera = actors.spawn_actor_from_class(unreal.CameraActor, unreal.Vector(0, 0, 10000))
lens = camera.get_component_by_class(unreal.CameraComponent)
lens.set_editor_property("constrain_aspect_ratio", False)
state = {"ready": time.monotonic() + FIRST_S, "index": 0, "task": None, "posed": False}


def ground_cm(x, y):
    hit = unreal.SystemLibrary.line_trace_single_for_objects(
        world, unreal.Vector(x, y, 500000), unreal.Vector(x, y, -500000), [unreal.ObjectTypeQuery.OBJECT_TYPE_QUERY1],
        False, not_ground, unreal.DrawDebugTrace.NONE, True)
    if hit is None:
        raise RuntimeError(f"no ground under {x:.0f}, {y:.0f} cm")
    return hit.to_tuple()[4].z


def finish(error=None):
    unreal.unregister_slate_post_tick_callback(handle)
    if error:
        (out / "error.txt").write_text(error)
    else:
        (out / "complete.json").write_text(json.dumps({"frames": state["index"], "map": world.get_path_name()}))
    camera.destroy_actor()
    unreal.SystemLibrary.quit_editor()


def tick(_delta):
    try:
        now = time.monotonic()
        if now < state["ready"]:
            return
        if state["index"] == len(plan["views"]):
            finish()
            return
        view = plan["views"][state["index"]]
        target = out / (view["name"] + ".png")
        if state["task"] is not None:
            if not state["task"].is_task_done() or not target.exists() or target.stat().st_size == 0:
                if now > state["deadline"]:
                    raise RuntimeError(f"the screenshot did not finish: {target.name}")
                return
            state["task"], state["posed"] = None, False
            state["index"] += 1
            return
        if not state["posed"]:
            # X is grid north and Y grid east, in centimetres from the tile centre.
            x, y = 100 * view["north_m"], 100 * view["east_m"]
            where = unreal.Vector(x, y, ground_cm(x, y) + 100 * view["agl_m"])
            rotation = unreal.Rotator(roll=0, pitch=view["pitch_deg"], yaw=view["heading_deg"])
            if view.get("conditions"):
                environment = next((actor for actor in actors.get_all_level_actors()
                                    if actor.get_class().get_name() == "EnvGenEnvironment"), None)
                if environment is None:
                    raise RuntimeError("the level has no EnvGenEnvironment to set conditions on")
                unknown = environment.set_from_text(view["conditions"])
                if unknown:
                    raise RuntimeError(f"conditions not understood: {unknown}")
            lens.set_editor_property("field_of_view", view.get("fov_deg", 75))
            camera.set_actor_location_and_rotation(where, rotation, False, False)
            unreal.EditorLevelLibrary.set_level_viewport_camera_info(where, rotation)
            (out / (view["name"] + ".json")).write_text(json.dumps(view | {"camera_cm": [where.x, where.y, where.z]}))
            state["posed"], state["ready"] = True, now + SETTLE_S
            return
        width, height = plan.get("resolution", [1920, 1080])
        state["task"] = unreal.AutomationLibrary.take_high_res_screenshot(width, height, str(target), camera=camera, force_game_view=True)
        state["deadline"] = time.monotonic() + 300
    except Exception:
        finish(traceback.format_exc())


handle = unreal.register_slate_post_tick_callback(tick)

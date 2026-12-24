"""Package an environment for flight: the level with a flight simulator's Unreal plugin compiled in.

The library entry (`package.py`) is a plain Unreal map. A simulator that drives vehicles through Project AirSim
(github.com/iamaisim/ProjectAirSim, MIT) needs more: a packaged game that holds the map and that plugin. This makes
one, next to the map:

    <library>/<name>/flight/
        flight.json     what to start, the home point, where a vehicle can stand, the Project AirSim commit
        Windows/        the packaged game

`flight.json` is what the MRR simulation launcher's `mrrsim env` reads; nothing in it is specific to that launcher.
The Project AirSim checkout must already be built for the same engine (`build.cmd simlibs_release` with UE_ROOT set):
this copies its plugins, it does not build its libraries.
"""
from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

FLIGHT_VERSION = 1
GAME_MODE = "/Script/ProjectAirSim.ProjectAirSimGameMode"
PLUGINS = ("ProjectAirSim", "Drone", "Rover")
EDITOR_ONLY = ("PythonScriptPlugin", "EditorScriptingUtilities")
# A vehicle is set down this far above the ground, so it settles onto it and never starts inside it.
SPAWN_CLEARANCE_M = 2.0
# Clear of Project AirSim's own ports (8989, 8990, and 9002 upward for vehicles).
CONDITIONS_PORT = 8998
HOST = Path(__file__).resolve().parent.parent / "unreal" / "Host"


def describe(environment: dict, exe: str, commit: str) -> dict:
    """The flight.json of an environment: its origin as the home point, its spawn spot in north-east-down."""
    geo = environment["georeference"]
    spawn = environment.get("spawn") or {"north_m": 0.0, "east_m": 0.0, "up_m": 0.0}
    side = environment.get("tile", {}).get("size_m")
    return {
        "flight_version": FLIGHT_VERSION,
        "name": environment["name"],
        "title": f"envgen map{f', {side / 1000:g} km' if side else ''}, live weather and seasons",
        "exe": exe,
        # The level names its own game mode; the simulator's replaces it for this run.
        "args": [f"{environment['map']}?game={GAME_MODE}", f"-EnvGenControl={CONDITIONS_PORT}"],
        # Weather, season and time of day are set by sending words to this port on the same machine.
        "conditions_port": CONDITIONS_PORT,
        "home": {"latitude": geo["origin_latitude_deg"], "longitude": geo["origin_longitude_deg"],
                 "altitude": geo["origin_height_m"]},
        "spawn": {"north_m": spawn["north_m"], "east_m": spawn["east_m"],
                  "down_m": round(-(spawn["up_m"] + SPAWN_CLEARANCE_M), 2)},
        # Grid north is the map's X; true north differs by this much, which a compass in the simulator will not show.
        "true_north_from_grid_north_deg": geo.get("true_north_from_grid_north_deg", 0.0),
        "engine": environment["engine"].removeprefix("UE_"),
        "projectairsim_ref": commit,
    }


BUILT = ("Binaries", "Intermediate")


def _refresh(source: Path, target: Path) -> None:
    """Make `target` a copy of `source`, keeping what the compiler left there so the next build is short."""
    if target.is_dir():
        for child in target.iterdir():
            if child.name not in BUILT:
                shutil.rmtree(child) if child.is_dir() else child.unlink()
    shutil.copytree(source, target, dirs_exist_ok=True, ignore=shutil.ignore_patterns(*BUILT))


def stage(entry: Path, projectairsim: Path, project: Path) -> None:
    """Lay out an Unreal project holding the environment's level and plugin and Project AirSim's plugins. An
    earlier project there is refreshed, not replaced: its compiled modules are ten gigabytes and ten minutes."""
    plugins = projectairsim / "unreal" / "Blocks" / "Plugins"
    if not (plugins / "ProjectAirSim" / "SimLibs").is_dir():
        raise FileNotFoundError(
            f"{projectairsim} has no built simulation libraries: run its build.cmd simlibs_release with UE_ROOT set "
            "to this engine first")
    project.mkdir(parents=True, exist_ok=True)
    for child in project.iterdir():
        if child.name not in (*BUILT, "Plugins"):
            shutil.rmtree(child) if child.is_dir() else child.unlink()
    shutil.copytree(HOST, project, dirs_exist_ok=True)
    shutil.copytree(entry / "Content", project / "Content")
    used = ["EnvGen"] + [name for name in PLUGINS if (plugins / name).is_dir()]
    _refresh(entry / "Plugins" / "EnvGen", project / "Plugins" / "EnvGen")
    for name in used[1:]:
        _refresh(plugins / name, project / "Plugins" / name)
    for stale in (project / "Plugins").iterdir():
        if stale.name not in used:
            shutil.rmtree(stale)
    descriptor = project / "EnvGenHost.uproject"
    document = json.loads(descriptor.read_text())
    document["Plugins"] = [plugin for plugin in document["Plugins"] if plugin["Name"] not in EDITOR_ONLY] + [
        {"Name": name, "Enabled": True} for name in used[1:]]
    descriptor.write_text(json.dumps(document, indent="\t") + "\n")
    with (project / "Config" / "DefaultGame.ini").open("a") as config:
        # Nothing in the level refers to the vehicles, so the cook would leave them out.
        config.write("\n[/Script/UnrealEd.ProjectPackagingSettings]\n" + "".join(
            f'+DirectoriesToAlwaysCook=(Path="{path}")\n' for path in ("/ProjectAirSim", "/Drone", "/Game/EnvGen")))


def package(entry: Path, projectairsim: Path, engine_root: Path, work: Path, configuration: str = "Development") -> Path:
    """Build `<entry>/flight` from the library entry `entry`. Returns the folder. `work` holds the project the game
    is compiled in, shared by every environment and kept between runs, and the log."""
    environment = json.loads((entry / "environment.json").read_text())
    commit = subprocess.run(["git", "-C", str(projectairsim), "rev-parse", "HEAD"], capture_output=True, text=True,
                            check=True).stdout.strip()
    project, archive = work / "FlightHost", work / "FlightArchive"
    stage(entry, projectairsim, project)
    if archive.exists():
        shutil.rmtree(archive)
    log = work / "flight-package.log"
    with log.open("w") as output:
        done = subprocess.run(
            [str(engine_root / "Engine" / "Build" / "BatchFiles" / "RunUAT.bat"), "BuildCookRun",
             f"-project={project / 'EnvGenHost.uproject'}", "-platform=Win64", f"-clientconfig={configuration}",
             "-build", "-cook", "-stage", "-pak", "-archive", f"-archivedirectory={archive}",
             f"-map={environment['map']}", "-nop4", "-utf8output", "-unattended", "-nosplash"],
            stdout=output, stderr=subprocess.STDOUT)
    exe = "Windows/EnvGenHost/Binaries/Win64/" + ("EnvGenHost.exe" if configuration == "Development"
                                                    else f"EnvGenHost-Win64-{configuration}.exe")
    if done.returncode or not (archive / exe).is_file():
        raise RuntimeError(f"packaging for flight failed; see {log}")
    target = entry / "flight"
    if target.exists():
        shutil.rmtree(target)
    target.mkdir()
    shutil.move(str(archive / "Windows"), str(target / "Windows"))
    (target / "flight.json").write_text(json.dumps(describe(environment, exe, commit), indent="\t") + "\n")
    # The staged and cooked copies are as large as the package and are made again every time.
    shutil.rmtree(project / "Saved", ignore_errors=True)
    shutil.rmtree(archive, ignore_errors=True)
    return target

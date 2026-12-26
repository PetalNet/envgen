"""One command from a point on the map to an environment in the library.

The stages run in order and each records what it finished in `state.json`, so a run that stops (a network
failure, a closed terminal) resumes at the stage it reached. The data stages cache their own work, so a stage
that is run again only repeats what changed.

    resolve   find every source for the point and write site.json
    data      acquire, analyse and plan: build.json and its rasters
    level     the Unreal editor builds the level from build.json
    capture   screenshots of the level from the standard views, and a contact sheet
    package   copy the level and its manifest into the library
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

from . import resolve as resolving
from . import rocks
from .site import SiteError

STAGES = ("resolve", "data", "level", "capture", "package")
UNREAL = Path(__file__).resolve().parent.parent / "unreal"
# Content the level build writes; this is the whole environment as the engine sees it.
LEVEL_CONTENT = "Content/EnvGen"


class PipelineError(RuntimeError):
    """A stage failed in a way that running it again unchanged will not fix."""


def default_home() -> Path:
    """Where work and the library live unless told otherwise: outside the repository, so no site data enters it."""
    return Path(os.environ.get("ENVGEN_HOME") or Path.home() / "envgen")


def find_engine(given: str | None) -> Path:
    """The engine to build with: the one named, the one in ENVGEN_ENGINE, or the newest installed."""
    if given or os.environ.get("ENVGEN_ENGINE"):
        root = Path(given or os.environ["ENVGEN_ENGINE"])
        if not (root / "Engine/Build/Build.version").is_file():
            raise PipelineError(f"{root} is not an Unreal Engine install")
        return root
    installs = sorted(
        (path for path in Path(os.environ.get("ProgramFiles", "C:/Program Files"), "Epic Games").glob("UE_*")
         if (path / "Engine/Build/Build.version").is_file()),
        key=lambda path: [int(part) for part in path.name[3:].split(".") if part.isdigit()],
    )
    if not installs:
        raise PipelineError("no Unreal Engine install found; pass --engine or set ENVGEN_ENGINE")
    return installs[-1]


def _powershell(script: Path, *arguments: str, log: Path) -> None:
    command = ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script), *arguments]
    with log.open("ab") as output:
        output.write(f"\n$ {' '.join(command)}\n".encode())
        output.flush()
        finished = subprocess.run(command, stdout=output, stderr=subprocess.STDOUT)
    if finished.returncode:
        tail = log.read_text(errors="replace").splitlines()[-15:]
        raise PipelineError(f"{script.name} failed (exit {finished.returncode}); see {log}\n" + "\n".join(tail))


def build_data_for(site_path: Path, out: Path, cache: Path, say=print, **options) -> dict:
    """The data stage. What turns out not to fit this ground is left out and the build repeated.

    Seasonal reflectance needs open sunlit ground, and a tile of closed forest has none. A mapped road or lot
    whose outline the build cannot use is dropped on its own; the rest of the streets stay.
    """
    import re

    from .build import build as build_data

    for _ in range(40):
        try:
            return build_data(site_path, out, cache, **options)
        except SiteError as error:
            site = json.loads(site_path.read_text())
            sources = site.get("sources", {})
            feature = re.match(r"feature (\S+): ", str(error))
            if "sources.reflectance" in str(error) and "reflectance" in sources:
                say(f"  reflectance left out: {str(error).split(': ', 1)[-1]}")
                del sources["reflectance"]
                site_path.write_text(json.dumps(site, indent="\t") + "\n")
            elif feature and sources.get("streetscape", {}).get("kind") == "file":
                streets_path = site_path.parent / sources["streetscape"]["path"]
                streets = json.loads(streets_path.read_text())
                kept = [item for item in streets["features"] if item.get("id") != feature.group(1)]
                if len(kept) == len(streets["features"]):
                    raise
                say(f"  left out of the streets: {error}")
                streets["features"] = kept
                streets_path.write_text(json.dumps(streets, separators=(",", ":")) + "\n")
            else:
                raise
    raise PipelineError(f"too many unusable inputs for {site_path}")


class Run:
    """One environment's work directory and what has been done in it."""

    def __init__(self, name: str, home: Path, library: Path | None, say=print):
        self.name = name
        self.work = home / "work" / name
        self.library = library or home / "library"
        self.say = say
        self.work.mkdir(parents=True, exist_ok=True)
        self.state_path = self.work / "state.json"
        self.state = json.loads(self.state_path.read_text()) if self.state_path.is_file() else {"done": {}}

    def done(self, stage: str, key) -> bool:
        return self.state["done"].get(stage, {}).get("key") == key

    def finish(self, stage: str, key, started: float, **facts) -> None:
        self.state["done"][stage] = {"key": key, "seconds": round(time.time() - started, 1), **facts}
        # A later stage built on the old result is stale.
        for later in STAGES[STAGES.index(stage) + 1:]:
            self.state["done"].pop(later, None)
        self.state_path.write_text(json.dumps(self.state, indent="\t") + "\n")

    @property
    def site_json(self) -> Path:
        return self.work / "site" / "site.json"

    @property
    def build_json(self) -> Path:
        return self.work / "build" / "build.json"

    @property
    def host(self) -> Path:
        return self.work / "Host"


def run(
    *, name: str, lat: float | None = None, lon: float | None = None, size_m: float = 1008.0,
    site: Path | None = None, target_date: str, seed: int = 1, layers: frozenset[str] | None = None,
    home: Path | None = None, library: Path | None = None, engine: str | None = None,
    until: str = "package", lot_dressing: str = "invented", distributable: bool = False, fresh: bool = False,
    say=print,
) -> dict:
    """Run the stages up to `until` for one environment, and return what is known about it."""
    if until not in STAGES:
        raise PipelineError(f"--until must be one of {', '.join(STAGES)}")
    home = home or default_home()
    layers = layers if layers is not None else frozenset({"buildings", "reflectance", "roads"})
    if site is None and lat is not None and lon is not None and resolving.tile_side(size_m) > resolving.MAX_TILE_M:
        return run_world(name=name, lat=lat, lon=lon, size_m=size_m, target_date=target_date, seed=seed, layers=layers,
                         home=home, library=library, engine=engine, until=until, lot_dressing=lot_dressing,
                         distributable=distributable, fresh=fresh, say=say)
    job = Run(name, home, library, say)
    if fresh:
        job.state = {"done": {}}
    cache = home / "cache"

    # resolve
    started = time.time()
    if site:
        key = {"site": str(site.resolve()), "mtime": site.stat().st_mtime}
        if not job.done("resolve", key):
            job.site_json.parent.mkdir(parents=True, exist_ok=True)
            # The site's own directory holds the files it names by relative path, so it is used where it is.
            job.state["site"] = str(site.resolve())
            job.finish("resolve", key, started)
    else:
        if lat is None or lon is None:
            raise PipelineError("give --lat and --lon, or a site.json")
        key = {"lat": lat, "lon": lon, "size_m": size_m, "target_date": target_date, "seed": seed, "layers": sorted(layers),
               "resolver": resolving.VERSION}
        if not job.done("resolve", key):
            say(f"[resolve] finding sources for {name}")
            resolving.resolve(lat, lon, size_m, name, job.site_json.parent, target_date=target_date, seed=seed,
                              cache=cache, layers=layers, log=lambda line: say(f"  {line}"))
            job.state["site"] = str(job.site_json)
            job.finish("resolve", key, started)
    site_path = Path(job.state["site"])
    if until == "resolve":
        return job.state

    # data
    started = time.time()
    say(f"[data] building rasters and the plan for {name}")
    manifest = build_data_for(site_path, job.build_json.parent, cache, say, internal_build=not distributable,
                              lot_dressing=lot_dressing)
    restricted = bool(manifest.get("internal_only"))
    data_key = {"manifest": _digest(job.build_json)}
    if not job.done("data", data_key):
        job.finish("data", data_key, started, internal_only=restricted)
    if until == "data":
        return job.state

    # level
    if sys.platform != "win32":
        raise PipelineError("the level stage runs the Unreal editor and needs Windows")
    engine_root = find_engine(engine)
    materials = home / "materials"
    log = job.work / "level.log"
    level_key = {"data": data_key, "engine": engine_root.name, "plugin": _tree_digest(UNREAL / "Plugins"), "materials": _materials_digest()}
    if not job.done("level", level_key):
        started = time.time()
        say(f"[level] building the level with {engine_root.name} (log: {log})")
        _powershell(UNREAL / "fetch-materials.ps1", "-Directory", str(materials), log=log)
        rocks.convert(Path(materials))
        arguments = ["-EngineRoot", str(engine_root), "-WorkDir", str(job.host), "-Manifest", str(job.build_json),
                     "-Materials", str(materials), "-TimeoutSeconds", "14400"]
        if restricted or not distributable:
            arguments.append("-InternalBuild")
        elif job.host.exists():
            # A distributable level needs a work directory with no earlier files in it.
            shutil.rmtree(job.host)
        _powershell(UNREAL / "build-level.ps1", *arguments, log=log)
        receipt = json.loads((job.host / "Saved/EnvGen/build_receipt.json").read_text(encoding="utf-8-sig"))
        job.finish("level", level_key, started, receipt={k: receipt.get(k) for k in ("succeeded", "internal_only")})
    if until == "level":
        return job.state

    # capture
    captures = job.work / "captures"
    if not job.done("capture", {"level": level_key}):
        started = time.time()
        say(f"[capture] photographing the level into {captures}")
        capture(job, manifest, engine_root, captures)
        job.finish("capture", {"level": level_key}, started, frames=len(list(captures.glob("*.png"))))
    if until == "capture":
        return job.state

    # package
    package_key = {"level": level_key}
    target = job.library / name
    if not job.done("package", package_key) or not (target / "environment.json").is_file():
        started = time.time()
        say(f"[package] writing {target}")
        from .package import write_package

        write_package(job, target, manifest, engine_root)
        job.finish("package", package_key, started, path=str(target))
    say(f"done: {target}")
    return job.state


def run_world(
    *, name: str, lat: float, lon: float, size_m: float, target_date: str, seed: int, layers: frozenset[str],
    home: Path, library: Path | None, engine: str | None, until: str, lot_dressing: str, distributable: bool,
    fresh: bool, say=print,
) -> dict:
    """A map of many tiles: every tile through resolve, data and level, then the level that joins them.

    Tiles are built from the middle outwards and each is recorded as it finishes, so a run that stops resumes
    at the next tile. A tile that cannot be built (a source with a gap, say) is reported and left as its
    neighbours' far ground; running the command again tries it again.
    """
    from pyproj import Transformer

    from . import world as worlds

    job = Run(name, home, library, say)
    if fresh:
        job.state = {"done": {}}
    cache = home / "cache"
    plan = worlds.layout(lat, lon, size_m)
    order = worlds.nearest_first(plan)
    to_ll = Transformer.from_crs(plan["crs"], 4326, always_xy=True)
    tiles_state = job.state.setdefault("tiles", {})
    plan_key = {"lat": lat, "lon": lon, "count": plan["count"], "target_date": target_date, "seed": seed, "layers": sorted(layers)}
    if job.state.get("plan") != plan_key:
        tiles_state.clear()
        job.state["plan"] = plan_key
    say(f"[world] {name}: {plan['count']} x {plan['count']} tiles of {plan['tile_m']:.0f} m, {plan['size_m'] / 1000:.1f} km a side")

    def save() -> None:
        job.state_path.write_text(json.dumps(job.state, indent="\t") + "\n")

    engine_root = find_engine(engine) if STAGES.index(until) >= STAGES.index("level") else None
    if engine_root and sys.platform != "win32":
        raise PipelineError("the level stage runs the Unreal editor and needs Windows")
    materials = home / "materials"
    log = job.work / "level.log"
    plugin = _tree_digest(UNREAL / "Plugins")
    compiled = False
    built, failed = [], []
    def build_tile(number: int, tile: dict) -> None:
        nonlocal compiled
        record = tiles_state.setdefault(tile["id"], {})
        tile_dir = job.work / "tiles" / tile["id"]
        site_dir, build_dir = tile_dir / "site", tile_dir / "build"
        started = time.time()
        try:
            if not (record.get("resolved") == resolving.VERSION and (site_dir / "site.json").is_file()):
                say(f"[tile {number}/{len(order)} {tile['id']}] finding sources")
                tile_lon, tile_lat = to_ll.transform(tile["east_m"], tile["north_m"])
                resolving.resolve(tile_lat, tile_lon, plan["tile_m"], f"{name}-{tile['id']}", site_dir,
                                  target_date=target_date, seed=seed, cache=cache, layers=layers,
                                  log=lambda line: None, frame=(plan["crs"], tile["east_m"], tile["north_m"]),
                                  surround=False)
                record["resolved"] = resolving.VERSION
                save()
            if until != "resolve":
                say(f"[tile {number}/{len(order)} {tile['id']}] rasters and plan")
                manifest = build_data_for(site_dir / "site.json", build_dir, cache, say,
                                          internal_build=not distributable, lot_dressing=lot_dressing)
                data_key = _digest(build_dir / "build.json")
                level_key = {"data": data_key, "engine": engine_root.name if engine_root else None, "plugin": plugin, "materials": _materials_digest()}
                if engine_root and record.get("level") != level_key:
                    say(f"[tile {number}/{len(order)} {tile['id']}] level")
                    if not compiled:
                        _powershell(UNREAL / "fetch-materials.ps1", "-Directory", str(materials), log=log)
                        rocks.convert(Path(materials))
                    arguments = ["-EngineRoot", str(engine_root), "-WorkDir", str(job.host), "-Manifest",
                                 str(build_dir / "build.json"), "-Materials", str(materials), "-Tile", tile["id"],
                                 "-TimeoutSeconds", "14400", "-InternalBuild"]
                    if compiled:
                        arguments.append("-SkipCompile")
                    _powershell(UNREAL / "build-level.ps1", *arguments, log=log)
                    compiled = True
                    record["level"] = level_key
                    record["seconds"] = round(time.time() - started, 1)
                    record.pop("error", None)
                    job.state["done"].pop("level", None)
                    save()
                if record.get("level") == level_key or not engine_root:
                    built.append(tile | {"build": str(build_dir), "internal_only": bool(manifest.get("internal_only"))})
        except (PipelineError, SiteError, resolving.ResolveError, OSError, ValueError, RuntimeError) as error:
            record["error"] = f"{type(error).__name__}: {error}"[:2000]
            failed.append(tile)
            save()
            say(f"[tile {number}/{len(order)} {tile['id']}] failed and left as far ground: {record['error'].splitlines()[0]}")

    for number, tile in enumerate(order, 1):
        build_tile(number, tile)
    # Most failures are the network's. Each failed tile gets two more tries, a while apart, before it is left out.
    for wait_s in (60, 600):
        if not failed:
            break
        again, failed[:] = list(failed), []
        say(f"[world] trying {len(again)} failed tiles again in {wait_s} s")
        time.sleep(wait_s)
        for tile in again:
            build_tile(order.index(tile) + 1, tile)
    failed = [tile["id"] for tile in failed]
    if until in ("resolve", "data"):
        return job.state
    if not built:
        raise PipelineError(f"no tile of {name} could be built; see {job.state_path}")
    if distributable and any(tile["internal_only"] for tile in built):
        raise PipelineError("a distributable map cannot hold tiles made from restricted sources")

    job.build_json.parent.mkdir(parents=True, exist_ok=True)
    world = worlds.write_world(plan, built, name, job.build_json)
    world_key = {"tiles": {tile["id"]: tiles_state[tile["id"]]["level"] for tile in built}}
    if not job.done("level", world_key):
        started = time.time()
        say(f"[level] joining {len(built)} tiles into one map")
        arguments = ["-EngineRoot", str(engine_root), "-WorkDir", str(job.host), "-World", str(job.build_json),
                     "-TimeoutSeconds", "14400", "-InternalBuild"]
        if compiled:
            arguments.append("-SkipCompile")
        _powershell(UNREAL / "build-level.ps1", *arguments, log=log)
        receipt = json.loads((job.host / "Saved/EnvGen/build_receipt.json").read_text(encoding="utf-8-sig"))
        job.finish("level", world_key, started, receipt={k: receipt.get(k) for k in ("succeeded", "tiles")},
                   failed_tiles=failed)
    if until == "level":
        return job.state

    captures = job.work / "captures"
    if not job.done("capture", {"level": world_key}):
        started = time.time()
        say(f"[capture] photographing the map into {captures}")
        centre = json.loads((Path(built[0]["build"]) / "build.json").read_text())
        capture(job, centre, engine_root, captures, world=world, centre_build=Path(built[0]["build"]))
        job.finish("capture", {"level": world_key}, started, frames=len(list(captures.glob("*.png"))))
    if until == "capture":
        return job.state

    target = job.library / name
    if not job.done("package", {"level": world_key}) or not (target / "environment.json").is_file():
        started = time.time()
        say(f"[package] writing {target}")
        from .package import write_package

        write_package(job, target, world, engine_root)
        job.finish("package", {"level": world_key}, started, path=str(target))
    say(f"done: {target}" + (f" ({len(failed)} tiles could not be built: {', '.join(failed)})" if failed else ""))
    return job.state


def capture(job: Run, manifest: dict, engine_root: Path, target: Path, timeout_s: int = 3600, *,
            world: dict | None = None, centre_build: Path | None = None) -> None:
    """Open the built map in the editor and take the planned screenshots, then lay them out on one sheet."""
    from . import views

    if target.exists():
        shutil.rmtree(target)
    target.mkdir(parents=True)
    if world:
        plan = views.write_world_plan(world, manifest, centre_build, job.work / "capture-plan.json")
    else:
        plan = views.write_plan(manifest, job.build_json.parent, job.work / "capture-plan.json")
    editor = engine_root / "Engine/Binaries/Win64/UnrealEditor.exe"
    command = [str(editor), str(job.host / "EnvGenHost.uproject"), "/Game/EnvGen/Maps/Site",
               f"-ExecutePythonScript={UNREAL / 'capture.py'}", "-RenderOffscreen", "-unattended", "-nosplash", "-nop4",
               "-nosound", "-AutoDeclinePackageRecovery", "-ForceRes", "-ResX=1920", "-ResY=1080",
               f"-abslog={job.work / 'capture.log'}"]
    environment = os.environ | {"ENVGEN_CAPTURE_PLAN": str(plan), "ENVGEN_CAPTURE_OUT": str(target)}
    try:
        subprocess.run(command, env=environment, timeout=timeout_s, check=False)
    except subprocess.TimeoutExpired as error:
        raise PipelineError(f"the capture did not finish within {timeout_s} s; see {job.work / 'capture.log'}") from error
    if (target / "error.txt").is_file():
        raise PipelineError(f"the capture failed:\n{(target / 'error.txt').read_text()}")
    if not (target / "complete.json").is_file():
        raise PipelineError(f"the editor closed before the capture finished; see {job.work / 'capture.log'}")
    views.contact_sheet(target, target / "sheet.jpg")


def _digest(path: Path) -> str:
    import hashlib

    return hashlib.sha256(path.read_bytes()).hexdigest()


def _materials_digest() -> str:
    """Which ground scans the level is built with."""
    import hashlib

    return hashlib.sha256((UNREAL / "materials.json").read_bytes()).hexdigest()[:16]


def _tree_digest(root: Path) -> str:
    import hashlib

    digest = hashlib.sha256()
    for path in sorted(root.rglob("*")):
        if path.is_file():
            digest.update(str(path.relative_to(root)).encode())
            digest.update(path.read_bytes())
    return digest.hexdigest()


__all__ = ["PipelineError", "Run", "SiteError", "STAGES", "default_home", "find_engine", "run"]

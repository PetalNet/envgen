"""Build an environment from a point on the map, list the library, or run one stage by hand.

    envgen build --lat 39.5 --lon -98.35 --size site --name plains
    envgen build site.json --name my-site          a hand-written site through every stage
    envgen build site.json --out build/            the data stages only
    envgen list | envgen info NAME | envgen doctor
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

from .site import SiteError


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="envgen", description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    build_parser = commands.add_parser("build", help="build an environment from coordinates or a site.json")
    build_parser.add_argument("site", type=Path, nargs="?", help="path to a hand-written site.json, in place of --lat and --lon")
    build_parser.add_argument("--lat", type=float, help="latitude of the centre, in degrees")
    build_parser.add_argument("--lon", type=float, help="longitude of the centre, in degrees")
    build_parser.add_argument("--size", default="site", help="side in metres, or a preset: field, site, district, region")
    build_parser.add_argument("--name", help="what to call the environment in the library")
    build_parser.add_argument("--date", help="YYYY-MM the map should look like when first loaded (default: the season of the aerial photo)")
    build_parser.add_argument("--seed", type=int, default=1, help="seed for everything invented (default 1)")
    build_parser.add_argument("--layers", default="buildings,reflectance,roads", help="optional layers, comma separated")
    build_parser.add_argument("--home", type=Path, help="work, cache and library root (default: ENVGEN_HOME or ~/envgen)")
    build_parser.add_argument("--library", type=Path, help="where finished environments go (default: HOME/library)")
    build_parser.add_argument("--engine", help="Unreal Engine install to build with (default: the newest installed)")
    build_parser.add_argument("--until", choices=("resolve", "data", "level", "package"), default="package",
                              help="stop after this stage")
    build_parser.add_argument("--distributable", action="store_true",
                              help="use only sources whose licence allows passing the map on")
    build_parser.add_argument("--fresh", action="store_true", help="forget what an earlier run finished")
    build_parser.add_argument("--out", type=Path, help="run only the data stages, writing build artifacts here")
    build_parser.add_argument("--cache", type=Path, help="directory for fetched sources (default: OUT/cache)")
    build_parser.add_argument(
        "--lot-dressing", choices=("none", "evidence", "rule", "invented"), default="invented",
        help="parking lot props to add: evidence only, plus rule-based fill, plus invented clutter (default)")
    build_parser.add_argument("--internal-build", action="store_true", help="allow restricted sources; never package this level for distribution")
    coverage = commands.add_parser("coverage", help="write a per-cell JSON inventory to stdout")
    coverage.add_argument("catalog", type=Path, help="local source records grouped by role")
    coverage.add_argument("grid", type=Path, help="JSON with crs, side_m and tiles (projected [west, south] pairs)")
    coverage.add_argument("--internal-build", action="store_true", help="include approved sources restricted to private work")
    intake_parser = commands.add_parser(
        "survey-intake", help="check local survey inputs before building",
        description="Check local, north-up survey rasters in the site's projected metre CRS without running the build. "
        "In sources.survey, declare date (YYYY-MM-DD), license, attribution, height_unit ('m') and vertical_datum.",
    )
    intake_parser.add_argument("site", type=Path, help="path to site.json")
    intake_parser.add_argument(
        "--check-points", type=Path,
        help="JSON object with source, method, used_for_fit (false), crs, vertical_datum, height_unit ('m') "
        "and points (at least two objects with id, easting, northing and elevation_m)",
    )
    roads_parser = commands.add_parser("roads", help="write a streetscape inventory of OpenStreetMap roads for a site")
    roads_parser.add_argument("site", type=Path, help="path to site.json")
    roads_parser.add_argument("--out", type=Path, required=True, help="inventory to write, for sources.streetscape")
    roads_parser.add_argument("--osm", type=Path, help="Overpass JSON to read; fetched and saved here when missing")
    list_parser = commands.add_parser("list", help="list the environments in the library")
    info_parser = commands.add_parser("info", help="print one environment's manifest")
    info_parser.add_argument("name")
    doctor_parser = commands.add_parser("doctor", help="check that this machine can build")
    flight_parser = commands.add_parser("flight", help="package an environment with Project AirSim, for a flight simulator")
    flight_parser.add_argument("name")
    flight_parser.add_argument("--projectairsim", type=Path, help="a Project AirSim checkout whose simulation libraries "
                               "are built for this engine (default: ENVGEN_PROJECTAIRSIM)")
    flight_parser.add_argument("--engine", help="Unreal Engine root (default: ENVGEN_ENGINE or the newest installed)")
    flight_parser.add_argument("--configuration", choices=("Development", "Shipping"), default="Development")
    for library_parser in (list_parser, info_parser, doctor_parser, flight_parser):
        library_parser.add_argument("--home", type=Path, help="work, cache and library root")
        library_parser.add_argument("--library", type=Path, help="where finished environments are")
    args = parser.parse_args(argv)

    if args.command == "flight":
        import os

        from . import flight, pipeline

        home = args.home or pipeline.default_home()
        entry = (args.library or home / "library") / args.name
        checkout = args.projectairsim or (Path(os.environ["ENVGEN_PROJECTAIRSIM"]) if os.environ.get("ENVGEN_PROJECTAIRSIM") else None)
        if not (entry / "environment.json").is_file():
            print(f"envgen: no environment named {args.name} in {entry.parent}", file=sys.stderr)
            return 1
        if checkout is None:
            parser.error("flight needs --projectairsim (or ENVGEN_PROJECTAIRSIM): a built Project AirSim checkout")
        try:
            target = flight.package(entry, checkout, pipeline.find_engine(args.engine), home / "flight",
                                    args.configuration)
        except (FileNotFoundError, RuntimeError, subprocess.CalledProcessError) as error:
            print(f"envgen: {error}", file=sys.stderr)
            return 1
        print(f"done: {target}\nchoose it in the simulator with: mrrsim env add \"{target}\"")
        return 0

    if args.command in ("list", "info", "doctor"):
        from . import pipeline
        from .package import list_library

        home = args.home or pipeline.default_home()
        library = args.library or home / "library"
        if args.command == "doctor":
            return _doctor(home, library)
        found = list_library(library)
        if args.command == "list":
            for item in found:
                side = item.get("tile", {}).get("size_m")
                print(f"{item['name']:<28} {side or '?':>6} m  {item['engine']:<8} {item['created']}")
            if not found:
                print(f"no environments in {library}")
            return 0
        match = [item for item in found if item["name"] == args.name]
        if not match:
            print(f"envgen: no environment named {args.name} in {library}", file=sys.stderr)
            return 1
        print(json.dumps(match[0], indent=2))
        return 0

    if args.command == "build" and args.out is None:
        from datetime import date

        from . import pipeline, resolve

        if args.site is None and (args.lat is None or args.lon is None):
            parser.error("build needs --lat and --lon, or a site.json")
        try:
            size = resolve.PRESETS[args.size] if args.size in resolve.PRESETS else float(args.size)
        except ValueError:
            parser.error(f"--size must be metres or one of {', '.join(resolve.PRESETS)}")
        name = args.name or (args.site.parent.name if args.site else f"site_{args.lat:.4f}_{args.lon:.4f}".replace("-", "m").replace(".", "p"))
        try:
            pipeline.run(
                name=name, lat=args.lat, lon=args.lon, size_m=size, site=args.site,
                target_date=args.date or (resolve.season_date(args.lat, args.lon) if args.lat is not None
                                          else date.today().strftime("%Y-%m")), seed=args.seed,
                layers=frozenset(part for part in args.layers.split(",") if part), home=args.home,
                library=args.library, engine=args.engine, until=args.until, lot_dressing=args.lot_dressing,
                distributable=args.distributable, fresh=args.fresh,
            )
        except (SiteError, FileNotFoundError, RuntimeError) as error:
            print(f"envgen: {error}", file=sys.stderr)
            return 1
        return 0
    if args.command == "build" and args.site is None:
        parser.error("build --out needs a site.json")

    if args.command == "roads":
        from . import roads
        from .site import load_site

        try:
            site = load_site(args.site)
            if args.osm and args.osm.is_file():
                osm = json.loads(args.osm.read_text())
            else:
                osm = roads.fetch(site.tile, site.crs)
                if args.osm:
                    args.osm.write_text(json.dumps(osm))
            found, summary = roads.inventory(osm, site.tile, site.crs)
        except (SiteError, OSError, ValueError) as error:
            print(f"envgen: {error}", file=sys.stderr)
            return 1
        args.out.write_text(json.dumps(found, separators=(",", ":")) + "\n")
        print(f"wrote {args.out}: {len(found['features'])} road surfaces; {json.dumps(summary)}")
        return 0

    if args.command == "coverage":
        from .catalog import coverage_report

        try:
            report = coverage_report(args.catalog, json.loads(args.grid.read_text()), internal_build=args.internal_build)
        except (KeyError, ValueError, TypeError, OSError, RuntimeError) as error:
            print(f"envgen: invalid coverage input: {error}", file=sys.stderr)
            return 1
        print(json.dumps(report, indent=2))
        return 0
    try:
        if args.command == "survey-intake":
            from .survey_intake import validate_survey

            print(json.dumps(validate_survey(args.site, args.check_points), indent=2, allow_nan=False))
            return 0
        from .build import build

        manifest = build(args.site, args.out, args.cache, internal_build=args.internal_build,
                         lot_dressing=args.lot_dressing)
    except (SiteError, FileNotFoundError, RuntimeError) as error:
        print(f"envgen: {error}", file=sys.stderr)
        return 1
    landscape = manifest["landscape"]
    fetched = sum(source["bytes_fetched"] for source in manifest["sources"].values())
    print(f"wrote {args.out / 'build.json'}")
    print(
        f"landscape {landscape['vertices']}x{landscape['vertices']} vertices, relief {landscape['max_m'] - landscape['min_m']:.1f} m"
    )
    print(f"fetched {fetched / 1e6:.1f} MB; stages reused: {', '.join(manifest['stages_reused']) or 'none'}")
    return 0


def _doctor(home: Path, library: Path) -> int:
    """Say what a build needs and whether this machine has it."""
    import shutil

    from . import pipeline

    problems = 0

    def check(what: str, ok: bool, detail: str) -> None:
        nonlocal problems
        problems += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {what}: {detail}")

    try:
        engine = pipeline.find_engine(None)
        check("engine", True, str(engine))
    except RuntimeError as error:
        check("engine", False, str(error))
    check("windows", sys.platform == "win32", sys.platform)
    home.mkdir(parents=True, exist_ok=True)
    free = shutil.disk_usage(home).free / 1e9
    check("disk", free > 40, f"{free:.0f} GB free under {home}; one environment takes about 20 GB of work space")
    try:
        import laspy  # noqa: F401

        check("lidar reader", True, "laspy")
    except ImportError:
        check("lidar reader", False, "install envgen[lidar] to read point clouds")
    print(f"library: {library}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())

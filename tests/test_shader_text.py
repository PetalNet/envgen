"""Shader text inside the C++ is only compiled by a full level build; this catches its commonest slip at once."""
import re
from pathlib import Path

SOURCE = Path(__file__).parents[1] / "unreal" / "Plugins" / "EnvGen" / "Source"


def used_after_undefined(code: str) -> list[str]:
    live, gone, wrong = set(), set(), []
    for line in code.splitlines():
        if match := re.match(r"\s*#define\s+(\w+)", line):
            live.add(match[1])
            gone.discard(match[1])
        elif match := re.match(r"\s*#undef\s+(\w+)", line):
            live.discard(match[1])
            gone.add(match[1])
        else:
            wrong += [line.strip() for name in gone if re.search(rf"\b{name}\s*\(", line.split("//")[0])]
    return wrong


def test_the_check_sees_a_macro_used_after_its_undef():
    assert used_after_undefined("#define N(p) p\nfloat a=N(1);\n#undef N\nfloat b=N(2);") == ["float b=N(2);"]


def test_no_shader_uses_a_macro_it_has_undefined():
    blocks = [(path.name, block) for path in SOURCE.rglob("*.cpp")
              for block in re.findall(r'R"\((.*?)\)"', path.read_text(encoding="utf-8"), re.S)]
    assert len(blocks) > 10
    assert {name: wrong for name, block in blocks if (wrong := used_after_undefined(block))} == {}


def test_no_shader_reuses_the_name_of_the_shared_wear_functions():
    # EnvGenPavingWear.h is pasted ahead of other shader text and declares `wear`.
    clashes = [(path.name, line.strip()) for path in SOURCE.rglob("*.cpp")
               for line in path.read_text(encoding="utf-8").splitlines() if re.search(r"\bwear\s*=[^=]", line)]
    assert clashes == []


def test_no_raw_string_is_longer_than_the_compiler_takes():
    """MSVC cuts off a wide raw string past 16380 bytes (C2026); a longer one is written as two side by side."""
    source = SOURCE
    seen = 0
    for path in [*source.rglob("*.cpp"), *source.rglob("*.h")]:
        for _, body in re.findall(r'R"(\w*)\((.*?)\)\1"', path.read_text(encoding="utf-8"), re.S):
            seen += 1
            assert len(body) < 8000, f"{path.name}: a raw string of {len(body)} characters; split it"
    assert seen

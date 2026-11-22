"""Every Halide generator schedule() must call widen_narrow_scalar_kernel_arguments.

Without it Halide 21 Vulkan passes scalar kernel arguments narrower than 32 bits
as narrow uniform-block members, which drivers misread: lifted bools on Mali
(docs/logs/2026-11-20/mainmerge/ROWCOL/ROOT_CAUSE.md) and a uint16 Input on Adreno
(docs/logs/2026-11-22/ol2-s8/badpixel-debug-opus/ROOT_CAUSE.md).
The generator list comes from the directory; a new generator is covered at once.
"""
from pathlib import Path

GENERATORS_DIRECTORY = Path(__file__).resolve().parents[2] / "generators"
SCHEDULE_DEFINITION = "void schedule()"
WIDEN_CALL = "widen_narrow_scalar_kernel_arguments(get_pipeline())"


def test_every_schedule_widens_narrow_scalar_kernel_arguments():
    generator_sources = sorted(GENERATORS_DIRECTORY.glob("*Generator.cpp"))
    assert generator_sources, f"no *Generator.cpp found in {GENERATORS_DIRECTORY}"
    offenders = []
    for source in generator_sources:
        text = source.read_text(encoding="utf-8")
        schedules, widened = text.count(SCHEDULE_DEFINITION), text.count(WIDEN_CALL)
        if schedules == 0 or widened < schedules:
            offenders.append(f"{source.name}: {schedules} schedule() definitions, {widened} {WIDEN_CALL} calls")
    assert not offenders, "generators missing widen_narrow_scalar_kernel_arguments:\n" + "\n".join(offenders)

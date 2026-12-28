#!/usr/bin/env python3
"""Build the Adreno 642L driver, its SMMU/PM4 code and the A660 firmware images (from the SM-T733 board's build-adreno6xx.py)."""
import argparse
import importlib.util
import json
from pathlib import Path

DRIVER = ("Service A6xxHwInit A6xxZap A6xxPower A6xxGmu A6xxSmmu Memory Cpu SmmuMemory SmmuContext Vm GmuMemory GmuContext GpuContext "
          "Ring CpInit Irq Submit Timer KernelTime UserClient Client Publish Accelerator Scheduler GpuProfile").split()
LATE = ("NativeAdrenoPublish", "NativeAdrenoAccelerator")
SMMU = ("", "Audit", "Context", "Live", "Mmio", "Program", "Streams", "TableMemory")
FIRMWARE = (("native_adreno_firmware_image", "a660_gmu.bin"), ("native_adreno_sqe_firmware_image", "a660_sqe.fw"),
            ("native_adreno_zap_metadata_image", "a660_zap.mdt"), ("native_adreno_zap_shader_image", "a660_zap.b02"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--layout", type=Path, required=True)
    args = parser.parse_args()
    tree = args.tree.resolve()
    output = tree / "build/zijin-gpu"
    output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("touch_build", Path(__file__).with_name("build-touch.py"))
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    recipes = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    records = {suffix: json.loads((recipes / recipe).read_text().strip().rstrip(","))
               for suffix, recipe in ((".cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"), (".c", "bsd/DEVELOPMENT/bsd_init.o.json"))}
    driver, smmu, pm4 = tree / "drivers/Adreno6xx", tree / "kits/ArmSmmu4K", tree / "kits/AdrenoPM4"
    includes = [driver, smmu, pm4, tree / "kits/AdrenoFirmware", tree / "kits/zijin/ZijinGpu"]
    sources = [driver / f"NativeAdreno{name}.cpp" for name in DRIVER] + [driver / "NativeAdrenoTaskPolicy.c"]
    sources += [smmu / f"ArmSmmu4K{name}.c" for name in SMMU] + [pm4 / "AdrenoPM4.c"]
    sources += [tree / "kits/zijin/ZijinGpu" / name for name in ("GpuResources.cpp", "GpuStartup.c", "SpiLines.cpp")]
    objects = []
    for source in sources:
        objects.append(output / (source.stem + ".o"))
        builder.compile_source(records[source.suffix], tree, source, objects[-1], output, source.stem in LATE, includes)

    # IOAcceleratorES of the original IOGPUFamily; the recorded 21H461 addresses use the reference prelink slide.
    plan = json.loads((tree / "scripts/data/ioaccelerator-base-abi.json").read_text())
    slide = json.loads(args.layout.read_text())["slide"] + 0x1000000
    text = "".join(f".globl {name}\n.set {name}, {int(address, 16) + slide:#x}\n" for name, address in (
        ("__ZN15IOAcceleratorESC2EPK11OSMetaClass", plan["protected_compatible_constructor_aliases"][0]),
        ("__ZN15IOAcceleratorESD2Ev", plan["nondeleting_destructor"]), ("__ZN15IOAcceleratorES10gMetaClassE", plan["metaclass"])))
    firmware = tree / ".cache/firmware/gpu"
    text += ".section __TEXT,__const\n" + "".join(
        f'.balign 16\n.globl _{symbol}\n_{symbol}:\n.incbin "{(firmware / name).resolve()}"\n'
        f".balign 8\n.globl _{symbol}_size\n_{symbol}_size: .quad {(firmware / name).stat().st_size}\n" for symbol, name in FIRMWARE)
    (output / "Inputs.S").write_text(text)
    objects.append(output / "Inputs.o")
    builder.run(["xcrun", "clang", "-target", "arm64-apple-ios17.0", "-c", output / "Inputs.S", "-o", objects[-1]], output, "inputs")
    archive = output / "libZijinGpu.a"
    archive.unlink(missing_ok=True)
    builder.run(["xcrun", "ar", "rcs", archive, *objects], output, "archive")
    print(archive)


if __name__ == "__main__":
    main()

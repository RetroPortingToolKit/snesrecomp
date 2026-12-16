"""An open-bus data read observes its own operand fetch inside an AOT block."""
from _helpers import make_lorom_bank0
from test_region_pacing import run_region_cases
from v2.emit_function import emit_function


def test_open_bus_after_long_and_absolute_operands(tmp_path):
    bodies, calls = [], []
    for m in (0, 1):
        for split in (False, True):
            name = f"FetchBus{m}{int(split)}"
            # Store a different value on the bus, then read an undriven
            # address with two distinct instruction lengths in one routine.
            load = "A9 CC" if m else "A9 CC CC"
            code = bytes.fromhex(load + " 85 10 AF FF 5F A0 85 20 AD FF 5F 85 22 60")
            bodies.append(emit_function(make_lorom_bank0({0x8000: code}), 0,
                                        0x8000, m, 1, func_name=name,
                                        instruction_blocks=split))
            image = ", ".join(f"0x{byte:02x}" for byte in code)
            calls.append(f"""{{
              const uint8 code[] = {{{image}}};
              prepare(&cpu, code, sizeof code, {m}, 1, 0);
              cpu.DB = 0x20;
              g_ram[0x6000] = 0x3c;
              {name}_M{m}X1(&cpu);
              if (g_other_exits || g_ram[0x20] != 0xa0 || g_ram[0x22] != 0x5f ||
                  (!{m} && (g_ram[0x21] != 0x3c || g_ram[0x23] != 0x3c))) {{
                fprintf(stderr, "{name}: long %02x:%02x, absolute %02x:%02x\\n",
                        g_ram[0x21], g_ram[0x20], g_ram[0x23], g_ram[0x22]);
                fails++;
              }}
            }}""")

    def bus(source):
        signature = "uint8 cpu_read8(CpuState *cpu, uint8 bank, uint16 addr) {"
        return source.replace(signature, signature + """
          if ((bank & 0x7f) == 0x20 && addr == 0x5fff) return cpu->open_bus;
        """)

    run_region_cases(tmp_path, cases=[], extra_emitted="\n".join(bodies),
                     extra_main="CpuState cpu;\n" + "\n".join(calls),
                     harness_transform=bus)

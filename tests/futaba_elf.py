"""Run the actual FT1 ARM code with stubbed kernel queues, CDC and flash.
Usage: python tests/futaba_elf.py path/to/zephyr/zmk.elf (pyelftools + unicorn).
"""
import struct
import sys
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_SP, UC_ARM_REG_PC, UC_ARM_REG_LR,
                               UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)

emu = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
emu.mem_map(0, 0x100000)
emu.mem_map(0x20000000, 0x40000)
with open(sys.argv[1], "rb") as image:
    elf = ELFFile(image)
    table = list(elf.get_section_by_name('.symtab').iter_symbols())
    symbols = {s.name: s['st_value'] for s in table}
    for segment in elf.iter_segments():
        if segment['p_type'] == "PT_LOAD" and segment['p_filesz']:
            emu.mem_write(segment['p_vaddr'], segment.data())

regs = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3]
stop = 0xF0000
flash = b""
fail = False
line = None
response = None
now = 1000
samples = []


def hook(name, callback):
    def intercept(uc, pc, size, context):
        args = [uc.reg_read(r) for r in regs]
        result = callback(*args)
        uc.reg_write(UC_ARM_REG_R0, result or 0)
        uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
    # Different translation units can emit separate copies of static helpers.
    for addr in {symbols[name] & ~1} | {s['st_value'] & ~1 for s in table if s.name == name}:
        emu.hook_add(UC_HOOK_CODE, intercept, begin=addr, end=addr)


def call(name, *args):
    emu.reg_write(UC_ARM_REG_SP, 0x20040000)
    emu.reg_write(UC_ARM_REG_LR, stop | 1)
    for reg, arg in zip(regs, args):
        emu.reg_write(reg, arg)
    emu.emu_start(symbols[name] | 1, stop, count=2000000)
    return emu.reg_read(UC_ARM_REG_R0)


def receive(queue, address, *_):
    global line
    if queue == symbols["samples"]:
        if not samples:
            return -1
        emu.mem_write(address, samples.pop(0))
        return 0
    assert queue == symbols["requests"]
    if line is None:
        emu.emu_stop()
    else:
        emu.mem_write(address, line + b"\0")
        line = None


def transmit(ring, data, size, _):
    global response
    assert ring == symbols["tx"]
    response = emu.mem_read(data, size).decode("ascii")
    assert response.endswith("\n") and size < 1536
    return size


def write_flash(key, data, size, _):
    global flash
    assert emu.mem_read(key, 10) == b"futaba/v1\0" and size == 276
    if fail:
        return -5
    flash = bytes(emu.mem_read(data, size))


def read_flash(_, data, size, unused):
    assert size == len(flash)
    emu.mem_write(data, flash)
    return size


def enqueue(queue, address, *_):
    assert queue == symbols["samples"]
    if len(samples) == 12:
        return -1
    samples.append(bytes(emu.mem_read(address, 28)))


def request(cmd):
    global line, response
    line = ("FT1 4294967295 " + cmd).encode()
    response = None
    call("console_thread")
    assert response and response.startswith("FT1 4294967295 "), (cmd, response)
    return response.strip().split()[2:]


for name in ["z_impl_k_sem_take", "cdc_acm_irq_callback_set", "cdc_acm_irq_rx_enable",
             "cdc_acm_irq_tx_enable"]:
    hook(name, lambda *_: 0)
hook("z_device_is_ready", lambda *_: 1)
hook("z_impl_k_msgq_get", receive)
hook("ring_buf_put", transmit)
hook("settings_save_one", write_flash)
hook("z_impl_k_msgq_put", enqueue)
hook("z_impl_k_msgq_purge", lambda *_: samples.clear())
hook("k_uptime_get_32", lambda *_: now)
hook("k_thread_runtime_stats_all_get", lambda *_: -1)
hook("futaba_stack_remaining", lambda *_: 900)
hook("zmk_battery_state_of_charge", lambda *_: 91)
hook("zmk_endpoints_selected", lambda dest, *_: emu.mem_write(dest, bytes(8)))
hook("zmk_ble_active_profile_index", lambda *_: 1)
hook("zmk_ble_profile_is_connected", lambda slot, *_: int(slot == 1))
hook("zmk_ble_profile_is_open", lambda slot, *_: int(slot >= 2))
hook("as_zmk_position_state_changed", lambda event, *_: event)
symbols["read_flash"] = stop + 64
hook("read_flash", read_flash)

boot_ram = bytes(emu.mem_read(0x20000000, 0x40000))
call("futaba_defaults", symbols["iqs5xx_config_0"])
data = request("GET")
assert data[:8] == ["OK", "0", "1", "futabadev", "0", "5", "49", "15"], data[:8]
assert len(data) == 8 + 45 + 11 * 16
assert data[53:69] == "467574616261 40 90 500 8000 50 55 200 100 24 1 2 1 1 1 1".split()
assert len(request("HEAT")) == 52
for position in range(50):
    for pressed in [1, 0]:
        emu.mem_write(0x20030000, struct.pack("<B3xIB", 255, position, pressed))
        call("count_press", 0x20030000)
assert request("HEAT")[3:] == ["1"] * 49
assert request("INFO")[3:] == "1000 -1 900 91 1 1 1 2 0 0 0".split()
assert request("TRACE 3") == ["ERR", "ARGS"]
assert request("TRACE 2")[3:] == ["0", "0", "0"]
assert call("futaba_trace_mode") == 2
call("futaba_resolution", 2000, 1200)
frame = struct.pack("<IihhhhHHHHBBBB", now, 880, -8, 10, -4, 5, 800, 920, 400, 500, 2, 13, 16, 7)
emu.mem_write(0x20030000, frame)
for i in range(13):
    call("futaba_sample", 2, 0x20030000)
trace = request("TRACE 2")
assert trace[3:6] == ["1", "2000", "1200"]
assert trace[6:] == "1000 -8 10 -4 5 880 16 13 2 7 800 400 920 500".split() * 12
now += 801
assert call("futaba_trace_mode") == 0
assert request("TRACE 1")[3] == "0"
assert call("futaba_trace_mode") == 1
request("TRACE 0")
assert call("futaba_trace_mode") == 0
assert request("USE 0 1 4") == ["OK", "4", "2"]
profile = "e697a5e5b8b8 40 75 500 8000 50 55 200 100 24 1 2 1 1 1 1"
assert request("SET 0 1 " + profile) == ["ERR", "STALE"]
assert request("SET 4 2 " + profile.replace("75", "200")) == ["ERR", "RANGE"]
assert request("SET 4 2 " + profile) == ["OK", "4", "3"]
fail = True
assert request("SAVE 4 3") == ["ERR", "FLASH"]
assert request("GET")[-32:-16] == profile.split()
assert request("GET")[-14] == "90"
fail = False
assert request("SAVE 4 3") == ["OK", "4", "4"]
assert request("GET")[-16:] == profile.split()
assert request("USE 4 4 1") == ["OK", "1", "5"]
emu.mem_write(0x20030000, b"v1\0")
assert call("load_bank", 0x20030000, len(flash), symbols["read_flash"] | 1, 0) == 0
data = request("GET")
assert data[1] == data[4] == "4" and data[-16:] == profile.split()
# Exercise the actual ZMK binding and the snapshot consumed by the input queue.
for slot in [1, 2, 3, 4, 5]:
    emu.mem_write(0x20030000, struct.pack("<III", 0, slot, 0))
    assert call("preset_pressed", 0x20030000, 0, 0, 0) == 0
    call("futaba_read_profile", 0x20030000)
    assert struct.unpack("<HH", emu.mem_read(0x20030000, 4)) == (40, 75 if slot == 5 else 90)
    assert request("GET")[1] == str(slot - 1)
emu.mem_write(0x20030000, b"v1\0")
flash = b"\xff" + flash[1:]
assert call("load_bank", 0x20030000, len(flash), symbols["read_flash"] | 1, 0) != 0
print("ARM FT1 protocol, validation, save failure and settings reload passed")

# Boot the polling driver with the ARM binary's actual device and config.
# Simulate a transient IQS550 NACK, then a failed configuration write. The
# driver must keep scheduling work, discard both bad frames and send motion
# only after one completed configuration transaction.
device = next(addr for name, addr in symbols.items() if name.startswith("__device_dts_ord_")
              and emu.mem_read(addr + 4, 4) == struct.pack("<I", symbols["iqs5xx_config_0"]))
work = []
events = []
writes = []
online = False
fail_write = False


def read_i2c(_, address, tx, size):
    if not online or address != 0x74:
        return -5
    reg = int.from_bytes(emu.mem_read(tx, size), "big")
    dest, length = struct.unpack("<II", emu.mem_read(emu.reg_read(UC_ARM_REG_SP), 8))
    if reg == 0:
        assert length == 6
        emu.mem_write(dest, struct.pack(">HHBB", 550, 0, 1, 0))
    else:
        assert reg == 0x0c and length == 10
        emu.mem_write(dest, struct.pack(">6Bhh", 15, 0, 0, 0, 0, 1, 120, 10))
    return 0


def write_i2c(_, buf, size, address):
    assert address == 0x74
    reg = int.from_bytes(emu.mem_read(buf, 2), "big")
    writes.append(reg)
    if fail_write and reg == 0x058f:
        return -5
    return 0


def run_poll():
    assert len(work) == 1
    call("iqs5xx_frame_work_handler", work.pop())
    assert len(work) == 1


hook("i2c_write_read", read_i2c)
hook("i2c_write", write_i2c)
hook("k_work_schedule_for_queue", lambda queue, item, *_: work.append(item))
hook("z_impl_k_sleep", lambda *_: 0)
hook("z_impl_k_usleep", lambda *_: 0)
hook("input_report", lambda dev, kind, code, value: events.append((kind, code, value)))
emu.mem_write(0x20000000, boot_ram)
assert call("iqs5xx_init", device) == 0
run_poll()
assert request("PAD")[3:] == ["-5", "0", "1", "-5"]
online = True
fail_write = True
run_poll()
assert not events and writes == [0x058f, 0xeeee]
fail_write = False
run_poll()
assert not events and writes[-2:] == [0x058e, 0xeeee]
assert request("PAD")[3:] == ["-5", "0", "3", "0"]
run_poll()
assert len(events) == 2 and events[0][2] > 0, events
# Also exercise a successful probe followed by a configuration failure,
# and a normal boot with no recovery delay.
for fail_write in [True, False]:
    emu.mem_write(0x20000000, boot_ram)
    events.clear()
    work.clear()
    writes.clear()
    assert call("iqs5xx_init", device) == 0
    if fail_write:
        assert request("PAD")[3:] == ["0", "-5", "0", "0"]
        fail_write = False
        run_poll()
        assert not events
        assert request("PAD")[3:] == ["0", "-5", "1", "0"]
    else:
        assert request("PAD")[3:] == ["0"] * 4
    run_poll()
    assert len(events) == 2 and events[0][2] > 0, events
print("ARM IQS550 startup NACK, failed register write, recovery and motion passed")

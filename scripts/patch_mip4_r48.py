import re

p = "drivers/input/touchscreen/melfas_mip4.c"
s = open(p).read()

anchor = "dev_err(&ts->client->dev, \"mip4_probe_ok:"
if anchor in s and "mip4_r48_wake" not in s:
    idx = s.find("\n", s.find(anchor))
    wake = '\n\t{ u8 wb[3] = { 0x06, 0x13, 0x00 }; int wret = i2c_master_send(ts->client, wb, 3); dev_err(&ts->client->dev, "mip4_r48_wake: ret=%d\\n", wret); }'
    s = s[:idx] + wake + s[idx:]
    print("MIP4_R48_WAKE_OK")

pat = re.compile(
    r"(static\s+(?:void|int)\s+mip4_(?:report_touch|report_input_event|input_event_handler)\s*\("
    r"\s*struct\s+mip4_ts\s*\*(\w+)\s*,\s*(?:const\s+)?u8\s*\*(\w+)[^)]*\)\s*\{)"
)
m = pat.search(s)
if m and "m21_dbg_cnt" not in s:
    ts, pkt = m.group(2), m.group(3)
    dbg = (
        "\n\tstatic int m21_dbg_cnt;\n"
        "\tif (m21_dbg_cnt < 10) {\n"
        "\t\tm21_dbg_cnt++;\n"
        f'\t\tdev_err(&{ts}->client->dev, "mip4_pkt[%d] sz=%u %*ph\\n", '
        f"m21_dbg_cnt, {ts}->event_size, ({ts}->event_size <= 12 ? (int){ts}->event_size : 12), {pkt});\n"
        "\t}\n"
    )
    s = s[:m.end()] + dbg + s[m.end():]
    print(f"MIP4_PKT_DBG_OK ts={ts} pkt={pkt}")
else:
    print("MIP4_PKT_DBG_SKIPPED")

open(p, "w").write(s)
print("=== MIP4_FNS ===")
for line in s.splitlines():
    if line.startswith("static ") and "mip4_" in line and "(" in line:
        print(line)

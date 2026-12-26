import re

p = "drivers/input/touchscreen/melfas_mip4.c"
s = open(p).read()

for hdr in ("<linux/workqueue.h>", "<linux/io.h>", "<linux/delay.h>"):
    if hdr not in s:
        s = f"#include {hdr}\n" + s

# 1. Exact Samsung mss100 format 8 (12 bytes)
s = s.replace("ts->event_format = 1; ts->event_size = 12;", "ts->event_format = 8; ts->event_size = 12;")

# 2. Never put mss100 to sleep in mip4_power_off
m_poff = re.search(r"(static\s+void\s+mip4_power_off\s*\(\s*struct\s+mip4_ts\s*\*(\w+)\s*\)\s*\{)", s)
assert m_poff, "mip4_power_off not found"
s = s[:m_poff.end()] + "\n\treturn;\n" + s[m_poff.end():]
print("MIP4_R51_NO_SLEEP_OK")

# 3. Exact Samsung mss100 EVENT_FORMAT_WITH_PRESSURE_2BYTE (format 8, 12-byte) parser
m_hp = re.search(
    r"(static\s+int\s+mip4_handle_packet\s*\(\s*struct\s+mip4_ts\s*\*(\w+)\s*,\s*(?:const\s+)?u8\s*\*(\w+)\s*\)\s*\{)",
    s,
)
assert m_hp, "mip4_handle_packet not found"
tsv, pv = m_hp.group(2), m_hp.group(3)
f8 = f"""
\tif ({tsv}->event_format == 8) {{
\t\tu8 type = ({pv}[0] & 0xF0) >> 4;
\t\tif (type == 1) {{
\t\t\tint id = ({pv}[0] & 0x0F) - 1;
\t\t\tbool touch = ({pv}[1] & 0x01) != 0;
\t\t\tint x = (({pv}[2] & 0x0F) << 8) | {pv}[3];
\t\t\tint y = ((({pv}[2] >> 4) & 0x0F) << 8) | {pv}[4];
\t\t\tint major = {pv}[10];
\t\t\tint minor = {pv}[11];
\t\t\tstatic int m21_f8_cnt;

\t\t\tif (m21_f8_cnt < 10) {{
\t\t\t\tm21_f8_cnt++;
\t\t\t\tdev_err(&{tsv}->client->dev,
\t\t\t\t\t"mip4_f8[%d]: id=%d t=%d x=%d y=%d raw=%*ph\\n",
\t\t\t\t\tm21_f8_cnt, id, touch, x, y, 12, {pv});
\t\t\t}}
\t\t\tif (id >= 0 && id < 10) {{
\t\t\t\tinput_mt_slot({tsv}->input, id);
\t\t\t\tinput_mt_report_slot_state({tsv}->input, MT_TOOL_FINGER, touch);
\t\t\t\tif (touch) {{
\t\t\t\t\tinput_report_abs({tsv}->input, ABS_MT_POSITION_X, x);
\t\t\t\t\tinput_report_abs({tsv}->input, ABS_MT_POSITION_Y, y);
\t\t\t\t\tinput_report_abs({tsv}->input, ABS_MT_TOUCH_MAJOR, major);
\t\t\t\t\tinput_report_abs({tsv}->input, ABS_MT_TOUCH_MINOR, minor);
\t\t\t\t}}
\t\t\t}}
\t\t}}
\t\treturn 0;
\t}}
"""
s = s[:m_hp.end()] + f8 + s[m_hp.end():]
print("MIP4_R51_FMT8_OK")

# 4. Track real IRQ count + 83Hz fallback poller
m_irq = re.search(r"(static\s+irqreturn_t\s+mip4_interrupt\s*\([^)]*\)\s*\{)", s)
assert m_irq, "mip4_interrupt not found"
decl = "static struct mip4_ts *m21_ts;\nstatic struct delayed_work m21_poll_work;\nstatic atomic_t m21_real_irq = ATOMIC_INIT(0);\nstatic int m21_poll_ticks;\n\n"
s = s[:m_irq.start()] + decl + s[m_irq.start():m_irq.end()] + "\n\tif (irq > 0) atomic_inc(&m21_real_irq);\n" + s[m_irq.end():]

m_open = re.search(r"(static\s+int\s+mip4_input_open\s*\(\s*struct\s+input_dev\s*\*(\w+)\s*\)\s*\{)", s)
assert m_open, "mip4_input_open not found"
poller = """static void m21_mip4_poll_fn(struct work_struct *work)
{
\tstruct mip4_ts *ts = m21_ts;
\tu8 cmd[2] = { 0x02, 0x10 };
\tu8 info = 0;
\tstruct i2c_msg msgs[2];
\tint ret;

\tif (!ts || atomic_read(&m21_real_irq) > 0)
\t\treturn;

\tmsgs[0].addr = ts->client->addr;
\tmsgs[0].flags = 0;
\tmsgs[0].len = 2;
\tmsgs[0].buf = cmd;
\tmsgs[1].addr = ts->client->addr;
\tmsgs[1].flags = I2C_M_RD;
\tmsgs[1].len = 1;
\tmsgs[1].buf = &info;

\tret = i2c_transfer(ts->client->adapter, msgs, 2);
\tif (m21_poll_ticks < 2 || m21_poll_ticks == 500 || m21_poll_ticks == 1500) {
\t\tdev_err(&ts->client->dev, "mip4_poll[%d]: ret=%d info=0x%02x\\n",
\t\t\tm21_poll_ticks, ret, info);
\t}
\tm21_poll_ticks++;

\tif (ret == 2 && (info & 0x7f) > 0 && info != 0xff)
\t\tmip4_interrupt(0, ts);

\tschedule_delayed_work(&m21_poll_work, msecs_to_jiffies(12));
}

"""
s = s[:m_open.start()] + poller + s[m_open.start():]

# 5. In mip4_probe: Dump gpp1/gpg3/i2c4 HW regs + force gpg3-1 HIGH if needed + read pname/fw + start poller
anchor = 'dev_err(&ts->client->dev, "mip4_probe_ok:'
assert anchor in s, "mip4_probe_ok anchor not found"
idx = s.find("\n", s.find(anchor))
probe_extra = """
\t{
\t\tvoid __iomem *pp = ioremap(0x139b0000, 0x200);
\t\tvoid __iomem *pi = ioremap(0x13870000, 0x100);
\t\tu8 c1[2] = { 0x01, 0x00 }, b1[16] = { 0 };
\t\tu8 c2[2] = { 0x01, 0x20 }, b2[8] = { 0 };
\t\tstruct i2c_msg m1[2] = {
\t\t\t{ .addr = ts->client->addr, .flags = 0, .len = 2, .buf = c1 },
\t\t\t{ .addr = ts->client->addr, .flags = I2C_M_RD, .len = 16, .buf = b1 },
\t\t};
\t\tstruct i2c_msg m2[2] = {
\t\t\t{ .addr = ts->client->addr, .flags = 0, .len = 2, .buf = c2 },
\t\t\t{ .addr = ts->client->addr, .flags = I2C_M_RD, .len = 8, .buf = b2 },
\t\t};
\t\tint r1, r2;
\t\tif (pp) {
\t\t\tu32 g3c = readl(pp + 0x120), g3d = readl(pp + 0x124);
\t\t\tdev_err(&ts->client->dev, "mip4_r52_gpp1: con=%08x dat=%08x pud=%08x drv=%08x\\n",
\t\t\t\treadl(pp + 0x20), readl(pp + 0x24), readl(pp + 0x28), readl(pp + 0x2c));
\t\t\tdev_err(&ts->client->dev, "mip4_r52_gpg3: con=%08x dat=%08x pud=%08x drv=%08x\\n",
\t\t\t\tg3c, g3d, readl(pp + 0x128), readl(pp + 0x12c));
\t\t\tif ((g3c & 0xf0) != 0x10 || !(g3d & 0x02)) {
\t\t\t\twritel((g3c & ~0xf0) | 0x10, pp + 0x120);
\t\t\t\twritel(g3d | 0x02, pp + 0x124);
\t\t\t\tmsleep(120);
\t\t\t\tdev_err(&ts->client->dev, "mip4_r52_forced_gpg3: con=%08x dat=%08x gpp1_dat=%08x\\n",
\t\t\t\t\treadl(pp + 0x120), readl(pp + 0x124), readl(pp + 0x24));
\t\t\t}
\t\t\tiounmap(pp);
\t\t}
\t\tif (pi) {
\t\t\tdev_err(&ts->client->dev, "mip4_r52_i2c4: con=%08x stat=%08x add=%08x ds=%08x lc=%08x\\n",
\t\t\t\treadl(pi + 0x00), readl(pi + 0x04), readl(pi + 0x08), readl(pi + 0x0c), readl(pi + 0x10));
\t\t\tiounmap(pi);
\t\t}
\t\tr1 = i2c_transfer(ts->client->adapter, m1, 2);
\t\tr2 = i2c_transfer(ts->client->adapter, m2, 2);
\t\tdev_err(&ts->client->dev, "mip4_r52_id: r1=%d pname=%16ph r2=%d fw=%8ph\\n", r1, b1, r2, b2);
\t}
\tm21_ts = ts;
\tINIT_DELAYED_WORK(&m21_poll_work, m21_mip4_poll_fn);
\tschedule_delayed_work(&m21_poll_work, msecs_to_jiffies(6000));
"""
s = s[:idx] + probe_extra + s[idx:]
open(p, "w").write(s)
print("MIP4_R52_ALL_OK")

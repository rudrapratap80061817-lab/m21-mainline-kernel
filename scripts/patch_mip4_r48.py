import re

p = "drivers/input/touchscreen/melfas_mip4.c"
s = open(p).read()

if "<linux/workqueue.h>" not in s:
    s = "#include <linux/workqueue.h>\n" + s

# 1. Switch forced event_format from 1 to exact Samsung mss100 format 8 (12 bytes)
s = s.replace("ts->event_format = 1; ts->event_size = 12;", "ts->event_format = 8; ts->event_size = 12;")

# 2. Prevent mip4_power_off from putting mss100 to sleep after probe
m_poff = re.search(r"(static\s+void\s+mip4_power_off\s*\(\s*struct\s+mip4_ts\s*\*(\w+)\s*\)\s*\{)", s)
assert m_poff, "mip4_power_off not found"
s = s[:m_poff.end()] + "\n\treturn;\n" + s[m_poff.end():]
print("MIP4_R50_NO_SLEEP_OK")

# 3. Always send ACTIVE wake cmd {0x06, 0x13, 0x00} inside mip4_enable()
m_en = re.search(r"(static\s+int\s+mip4_enable\s*\(\s*struct\s+mip4_ts\s*\*(\w+)\s*\)\s*\{)", s)
assert m_en, "mip4_enable not found"
ev = m_en.group(2)
en_wake = (
    f'\n\t{{ u8 wb[3] = {{ 0x06, 0x13, 0x00 }}; '
    f'int wret = i2c_master_send({ev}->client, wb, 3); '
    f'dev_err(&{ev}->client->dev, "mip4_r50_enable_wake: ret=%d\\n", wret); msleep(20); }}\n'
)
s = s[:m_en.end()] + en_wake + s[m_en.end():]
print("MIP4_R50_ENABLE_WAKE_OK")

# 4. Add exact Samsung mss100 EVENT_FORMAT_WITH_PRESSURE_2BYTE (format 8, 12-byte) parser in mip4_handle_packet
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
print("MIP4_R50_FMT8_PARSER_OK")

# 5. Track real IRQ count + 83Hz fallback poller if IRQ stays 0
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
\tif (m21_poll_ticks < 3 || (m21_poll_ticks % 500 == 0 && m21_poll_ticks <= 2000)) {
\t\tdev_err(&ts->client->dev, "mip4_poll[%d]: ret=%d info=0x%02x\\n",
\t\t\tm21_poll_ticks, ret, info);
\t}
\tm21_poll_ticks++;

\tif (ret == 2 && (info & 0x7f) > 0 && info != 0xff)
\t\tmip4_interrupt(0, ts);

\tschedule_delayed_work(&m21_poll_work, msecs_to_jiffies(12));
}

"""
dvar = m_open.group(2)
s = s[:m_open.start()] + poller + s[m_open.start():m_open.end()] + f'\n\tdev_err(&{dvar}->dev, "mip4_open_called\\n");\n' + s[m_open.end():]

anchor = 'dev_err(&ts->client->dev, "mip4_probe_ok:'
assert anchor in s, "mip4_probe_ok anchor not found"
idx = s.find("\n", s.find(anchor))
wake = (
    '\n\t{ u8 wb[3] = { 0x06, 0x13, 0x00 }; int wret = i2c_master_send(ts->client, wb, 3); '
    'dev_err(&ts->client->dev, "mip4_r50_probe_wake: ret=%d\\n", wret); }'
    '\n\tm21_ts = ts; INIT_DELAYED_WORK(&m21_poll_work, m21_mip4_poll_fn); '
    'schedule_delayed_work(&m21_poll_work, msecs_to_jiffies(6000));'
)
s = s[:idx] + wake + s[idx:]
open(p, "w").write(s)
print("MIP4_R50_ALL_OK")

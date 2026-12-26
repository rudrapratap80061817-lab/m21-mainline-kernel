import re

p = "drivers/input/touchscreen/melfas_mip4.c"
s = open(p).read()

if "<linux/workqueue.h>" not in s:
    s = "#include <linux/workqueue.h>\n" + s

# 1. Track real IRQ count in mip4_interrupt
m_irq = re.search(r"(static\s+irqreturn_t\s+mip4_interrupt\s*\([^)]*\)\s*\{)", s)
assert m_irq, "mip4_interrupt not found"
if "m21_real_irq" not in s:
    decl = "static struct mip4_ts *m21_ts;\nstatic struct delayed_work m21_poll_work;\nstatic atomic_t m21_real_irq = ATOMIC_INIT(0);\nstatic int m21_poll_ticks;\n\n"
    s = s[:m_irq.start()] + decl + s[m_irq.start():m_irq.end()] + "\n\tif (irq > 0) atomic_inc(&m21_real_irq);\n" + s[m_irq.end():]
    print("MIP4_R49_IRQ_HOOK_OK")

# 2. Insert 12ms fallback poller right before mip4_input_open + log open
m_open = re.search(r"(static\s+int\s+mip4_input_open\s*\(\s*struct\s+input_dev\s*\*(\w+)\s*\)\s*\{)", s)
assert m_open, "mip4_input_open not found"
if "m21_mip4_poll_fn" not in s:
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
    print("MIP4_R49_POLL_OK")

# 3. Wake + start delayed poller in mip4_probe
anchor = 'dev_err(&ts->client->dev, "mip4_probe_ok:'
assert anchor in s, "mip4_probe_ok anchor not found"
if "mip4_r48_wake" not in s:
    idx = s.find("\n", s.find(anchor))
    wake = (
        '\n\t{ u8 wb[3] = { 0x06, 0x13, 0x00 }; int wret = i2c_master_send(ts->client, wb, 3); '
        'dev_err(&ts->client->dev, "mip4_r48_wake: ret=%d\\n", wret); }'
        '\n\tm21_ts = ts; INIT_DELAYED_WORK(&m21_poll_work, m21_mip4_poll_fn); '
        'schedule_delayed_work(&m21_poll_work, msecs_to_jiffies(6000));'
    )
    s = s[:idx] + wake + s[idx:]
    print("MIP4_R49_WAKE_SCHED_OK")

# 4. Log first 10 raw touch packets in mip4_report_touch
pat = re.compile(
    r"(static\s+(?:void|int)\s+mip4_report_touch\s*\("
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

open(p, "w").write(s)

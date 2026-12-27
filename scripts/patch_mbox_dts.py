import os, re, sys
p = "arch/arm64/boot/dts/exynos/exynos9610.dtsi"
if not os.path.exists(p): sys.exit(0)
s = open(p).read()
m = re.search(r"(mailbox@11900000\s*\{[^}]*?)(\n\s*\};)", s, re.S)
if not m:
    print("MBOX_DTS_NODE_NOT_FOUND"); sys.exit(0)
body = m.group(1)
ins = ""
if "clocks =" not in body:
    ins += "\n\t\t\tclocks = <&cmu_apm CLK_GOUT_APM_MAILBOX_APM2AP_PCLK>;"
if "clock-names" not in body:
    ins += '\n\t\t\tclock-names = "pclk";'
if ins:
    s = s[:m.end(1)] + ins + s[m.end(1):]
    open(p, "w").write(s)
print("MBOX_DTS_PCLK_OK")

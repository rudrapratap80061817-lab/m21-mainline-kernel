ccflags-y += -DCONFIG_SOC_EXYNOS9610=1 -DCONFIG_SCSC_PLATFORM=1 -DCONFIG_SCSC_WIFIBT=1
ccflags-y += -DCONFIG_SCSC_BT=1 -DCONFIG_SCSC_BT_BLUEZ=1
ccflags-y += -I$(srctree)/drivers/misc/samsung/scsc_compat_74 -I$(srctree)/include/scsc -I$(srctree)/drivers/misc/samsung/scsc
ccflags-y += -include $(srctree)/drivers/misc/samsung/scsc_compat_74/scsc_compat_74.h
ccflags-y += -Wno-error -Wno-incompatible-pointer-types-discards-qualifiers

obj-y += scsc_bt.o
scsc_bt-y += scsc_bt_module.o scsc_shm.o scsc_avdtp_detect.o scsc_bluez.o

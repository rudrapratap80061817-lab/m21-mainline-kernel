#include "dev.h"
#include "ioctl.h"
int slsi_ioctl(struct net_device *dev, struct ifreq *rq, int cmd) { return -EOPNOTSUPP; }
int slsi_get_sta_info(struct net_device *dev, char *command, int buf_len) { return -EOPNOTSUPP; }
void slsi_fw_test_init(void *sdev, void *fwtest) {}
void slsi_fw_test_deinit(void *sdev, void *fwtest) {}
int slsi_fw_test_signal(void *sdev, void *fwtest, void *skb) { return 0; }
int slsi_fw_test_signal_with_udi_header(void *sdev, void *fwtest, void *skb) { return 0; }
void scsc_lerna_init(void) {}
void scsc_lerna_deinit(void) {}
void scsc_lerna_response(const void *message) {}

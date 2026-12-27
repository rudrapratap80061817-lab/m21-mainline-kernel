#include "dev.h"
#include "ioctl.h"
int slsi_ioctl(struct net_device *dev, struct ifreq *rq, int cmd) { return -EOPNOTSUPP; }
int slsi_get_sta_info(struct net_device *dev, char *command, int buf_len) { return -EOPNOTSUPP; }

#ifndef HUNK_LOADER_H
#define HUNK_LOADER_H

#include "hdfdev.h"

/* Find existing resident hdfmount.device, or load & install it if create_if_missing != 0. */
struct HDFDevBase *hdfdev_get_or_install(int create_if_missing, char *err_buf, unsigned int err_size);

#endif /* HUNK_LOADER_H */

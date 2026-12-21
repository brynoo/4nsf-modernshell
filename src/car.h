#ifndef CAR_H
#define CAR_H

#include "vwshm.h"   /* 4nsf-devkit apps/include (MPL-2.0), used unchanged */
#include "ui.h"

void car_decode(const VwSharedMemory *copy, car_t *out);

#endif

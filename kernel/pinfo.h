#ifndef PINFO_H
#define PINFO_H

#include "types.h"

struct pinfo {
  int pid;
  int ppid;
  int state;
  uint64 sz;
  char name[16];
  // MLFQ snapshot (also available with RR builds)
  int queue_level;
  uint waiting_ticks;
  int burst_time;
  int confidence;
};

#endif
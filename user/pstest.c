#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

int
main(void)
{
  int pid1 = fork();
  if(pid1 == 0){
    pause(50); 
    exit(0);
  }

  int pid2 = fork();
  if(pid2 == 0){
    pause(50);
    exit(0);
  }

  static struct pinfo buf[64]; // Avoid user stack overflow

  int n_all = getprocs(buf, 64);
  printf("Test 1 (max=64): found %d procs (parent pid=%d, child1=%d, child2=%d)\n",
         n_all, getpid(), pid1, pid2);
  if (n_all < 0) {
    printf("pstest: getprocs failed\n");
    exit(1);
  }
  int saw_parent = 0, saw_child1 = 0, saw_child2 = 0;
  for (int i = 0; i < n_all; i++) {
    if (buf[i].pid == getpid()) saw_parent = 1;
    if (buf[i].pid == pid1) saw_child1 = 1;
    if (buf[i].pid == pid2) saw_child2 = 1;
#ifdef SCHED_MLFQ
    // USED entries may be only partially initialized.
    if (buf[i].state != 1 &&
        (buf[i].queue_level < 1 || buf[i].queue_level > 3 ||
         buf[i].burst_time < 1 ||
         buf[i].confidence < 0 || buf[i].confidence > 100)) {
      printf("pstest: invalid MLFQ snapshot for pid=%d\n", buf[i].pid);
      exit(1);
    }
#endif
  }
  if (!saw_parent || !saw_child1 || !saw_child2) {
    printf("pstest: missing family processes\n");
    exit(1);
  }


  int n_small = getprocs(buf, 2);
  printf("Test 2 (max=2): returned %d procs\n", n_small);

  int n_inv = getprocs(buf, -5);
  printf("Test 3 (max=-5): returned %d (expected -1)\n", n_inv);

  if (n_small != 2 || n_inv != -1 || getprocs(0, 1) != -1) {
    printf("pstest: bounds validation failed\n");
    exit(1);
  }
  wait(0);
  wait(0);
  printf("pstest: PASS\n");
  exit(0);
}
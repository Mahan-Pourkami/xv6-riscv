#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  static char *states[] = {
    [0] "UNUSED",
    [1] "USED",
    [2] "SLEEPING",
    [3] "RUNNABLE",
    [4] "RUNNING",
    [5] "ZOMBIE"
  };

  static struct pinfo procs[64]; // Avoid user stack overflow
  int n = getprocs(procs, 64);

  if(n < 0){
    fprintf(2, "ps: getprocs failed\n");
    exit(1);
  }

#ifdef SCHED_MLFQ
  printf("PID\tPPID\tSTATE\t\tSIZE\tQ\tWAIT\tBURST\tCONF\tNAME\n");
#else
  printf("PID\tPPID\tSTATE\t\tSIZE\tNAME\n");
#endif
  for(int i = 0; i < n; i++){
    char *st = (procs[i].state >= 0 && procs[i].state <= 5) ? states[procs[i].state] : "???";
#ifdef SCHED_MLFQ
    printf("%d\t%d\t%s\t%ld\t%d\t%u\t%d\t%d\t%s\n",
           procs[i].pid, procs[i].ppid, st, procs[i].sz,
           procs[i].queue_level, procs[i].waiting_ticks,
           procs[i].burst_time, procs[i].confidence,
           procs[i].name);
#else
    printf("%d\t%d\t%s\t%ld\t%s\n",
           procs[i].pid, procs[i].ppid, st,
           procs[i].sz, procs[i].name);
#endif
  }

  exit(0);
}

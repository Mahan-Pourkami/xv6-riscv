#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

struct result {
  int pid;
  int nice;
  uint64 count;
};

int
main(void)
{
  int nices[2] = {0, 5};
  int duration = 100;
  int pfd[2];

  if(pipe(pfd) < 0){
    printf("cfstest: pipe failed\n");
    exit(1);
  }

  for(int i = 0; i < 2; i++){
    int pid = fork();
    if(pid < 0){
      printf("cfstest: fork failed\n");
      exit(1);
    }
    if(pid == 0){
      close(pfd[0]);
      setnice(getpid(), nices[i]);

      uint64 start = uptime();
      uint64 count = 0;
      while(uptime() - start < duration){
        count++;
      }

      struct result res;
      res.pid = getpid();
      res.nice = nices[i];
      res.count = count;

      write(pfd[1], &res, sizeof(res));
      close(pfd[1]);
      exit(0);
    }
  }

  close(pfd[1]);

  struct result r1, r2;
  int n1 = read(pfd[0], &r1, sizeof(r1));
  int n2 = read(pfd[0], &r2, sizeof(r2));
  close(pfd[0]);

  wait(0);
  wait(0);

  if(n1 == sizeof(r1))
    printf("Child PID=%d (nice=%d) -> count=%lu\n", r1.pid, r1.nice, r1.count);
  if(n2 == sizeof(r2))
    printf("Child PID=%d (nice=%d) -> count=%lu\n", r2.pid, r2.nice, r2.count);

  exit(0);
}
#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "pinfo.h"

static const int prio_to_weight[40] = {
  /* -20 */ 88761, 71755, 56483, 46273, 36291,
  /* -15 */ 29154, 23254, 18705, 14949, 11916,
  /* -10 */ 9548,  7620,  6100,  4904,  3906,
  /*  -5 */ 3121,  2501,  1991,  1586,  1277,
  /*   0 */ 1024,  820,   655,   526,   423,
  /*   5 */ 335,   272,   215,   172,   137,
  /*  10 */ 110,   87,    70,    56,    45,
  /*  15 */ 36,    29,    23,    18,    15,
};

static uint64
get_min_vruntime(void)
{
  struct proc *p;
  uint64 min_v = 0;
  int found = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == RUNNABLE || p->state == RUNNING) {
      if (!found || p->vruntime < min_v) {
        min_v = p->vruntime;
        found = 1;
      }
    }
  }
  return min_v;
}

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);
#ifdef SCHED_MLFQ
static uint mlfq_rng[NCPU];
#endif

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHED_MLFQ
  for (int i = 0; i < NCPU; i++)
    mlfq_rng[i] = 0x9e3779b9U ^ ((uint)(i + 1) * 2654435761U);
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;
#ifdef SCHED_MLFQ
  // The clock wakeup takes process locks while holding tickslock.
  acquire(&tickslock);
  uint entry_tick = ticks;
  release(&tickslock);
#endif

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;

  p->nice = 0;
  p->weight = prio_to_weight[20]; // 1024
  p->vruntime = get_min_vruntime();
  p->exec_ticks = 0;
  p->slice = 2;

  // Initialize MLFQ
  p->queue_level = MLFQ_Q3;
#ifdef SCHED_MLFQ
  p->queue_enter_tick = entry_tick;
#else
  p->queue_enter_tick = 0;
#endif
  p->waiting_ticks = 0;
  p->burst_time = 2;
  p->confidence = 50;
  p->quantum_ticks = 0;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->queue_level = 0; // Clear reused slot
  p->queue_enter_tick = 0;
  p->waiting_ticks = 0;
  p->burst_time = 0;
  p->confidence = 0;
  p->quantum_ticks = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->queue_level = MLFQ_Q1; // Init priority

  p->cwd = namei("/");

  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Shell from init
  if (p == initproc) {
    np->queue_level = MLFQ_Q1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->state = RUNNABLE;
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

#ifdef SCHED_MLFQ
// Account one system-wide tick for processes waiting to run.
void
mlfq_aging_tick(void)
{
  struct proc *p;
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue_level > MLFQ_Q1 &&
        p->queue_level <= MLFQ_Q3) {
      p->waiting_ticks++; // Count ready wait only
      if (p->waiting_ticks >= MLFQ_AGING_TICKS) {
        p->queue_level--;            // Promote only
        p->queue_enter_tick = ticks; // New queue entry
        p->waiting_ticks = 0;
      }
    }
    release(&p->lock);
  }
}
#endif

#ifdef SCHED_MLFQ
struct mlfq_candidate {
  int slot;
  int pid;
  int burst;
  int confidence;
};

// Independent deterministic PRNG stream per CPU, scheduler-only access.
static int
mlfq_random100(void)
{
  int cpu = cpuid(); // Interrupts are disabled in scheduler
  // LCG modulo 2^32: a=1664525, c=1013904223; odd c,
  // a-1 divisible by 4. Use upper bits to avoid weak low bits.
  mlfq_rng[cpu] = mlfq_rng[cpu] * 1664525U + 1013904223U;
  return (mlfq_rng[cpu] >> 16) % 100;
}

// Only the calling process can change its own SJF parameters.
int
mlfq_setparams(int burst, int confidence)
{
  if (burst < 1 || burst > 1000000 || confidence < 0 || confidence > 100)
    return -1;
  struct proc *p = myproc();
  acquire(&p->lock);
  p->burst_time = burst;
  p->confidence = confidence;
  release(&p->lock);
  return 0;
}
#endif

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

#ifdef SCHED_MLFQ
  int last_rr = -1; // Last RR slot
#endif

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
#ifdef SCHED_MLFQ
  rescan:
#endif
    intr_on();
    intr_off();

    int found = 0;

    #ifdef SCHEDULER_CFS
    struct proc *best = 0;
    uint64 sum_w = 0;


    for(p = proc; p < &proc[NPROC]; p++){
      acquire(&p->lock);
      if(p->state == RUNNABLE || p->state == RUNNING){
        sum_w += p->weight;
      }
      if(p->state == RUNNABLE){
        if(best == 0 ||
           p->vruntime < best->vruntime ||
           (p->vruntime == best->vruntime && p->pid < best->pid)){
          if(best != 0)
            release(&best->lock);
          best = p;
          continue;
        }
      }
      release(&p->lock);
    }

    if(best != 0){
    
      int s = (sum_w > 0) ? (12 * best->weight) / sum_w : 2;
      if(s < 2) s = 2;
      best->slice = s;
      best->exec_ticks = 0;

      best->state = RUNNING;
      c->proc = best;
      swtch(&c->context, &best->context);

      c->proc = 0;
      release(&best->lock);
    }

#endif

#ifdef SCHED_MLFQ

    // Scan queues
    for (int level = MLFQ_Q1; level <= MLFQ_Q3 && !found; level++) {

      // Approximate SJF: order by burst, then draw confidence.
      if (level == MLFQ_Q2) {
        struct mlfq_candidate choices[NPROC];
        int count = 0;
        for (int slot = 0; slot < NPROC; slot++) {
          p = &proc[slot];
          acquire(&p->lock);
          if (p->state == RUNNABLE && p->queue_level == MLFQ_Q2) {
            choices[count].slot = slot;
            choices[count].pid = p->pid;
            choices[count].burst = p->burst_time;
            choices[count].confidence = p->confidence;
            count++;
          }
          release(&p->lock);
        }

        // Insertion sort, stable by PID for equal bursts.
        for (int i = 1; i < count; i++) {
          struct mlfq_candidate key = choices[i];
          int j = i - 1;
          while (j >= 0 && (choices[j].burst > key.burst ||
                            (choices[j].burst == key.burst &&
                             choices[j].pid > key.pid))) {
            choices[j + 1] = choices[j];
            j--;
          }
          choices[j + 1] = key;
        }

        for (int i = 0; i < count; i++) {
          p = &proc[choices[i].slot];
          acquire(&p->lock);
          // A different CPU might have claimed or freed this slot.
          if (p->state == RUNNABLE && p->queue_level == MLFQ_Q2 &&
              p->pid == choices[i].pid && p->burst_time == choices[i].burst &&
              p->confidence == choices[i].confidence &&
              (i == count - 1 || mlfq_random100() <= choices[i].confidence)) {
            p->waiting_ticks = 0; // Stop waiting
            p->state = RUNNING;
            c->proc = p;
            swtch(&c->context, &p->context);
            mycpu()->intena = 0;
            c->proc = 0;
            found = 1;
          }
          release(&p->lock);
          if (found)
            break;
        }
        // A selected slot can change after the snapshot. Rescan priorities
        // before running Q3 or idling if all Q2 dispatch attempts raced.
        if (count > 0 && !found)
          goto rescan;
        continue;
      }

      // FCFS: oldest current entry into Q3 wins.
      if (level == MLFQ_Q3) {
        struct proc *oldest = 0;
        uint oldest_tick = 0;
        int oldest_pid = 0;

        for (p = proc; p < &proc[NPROC]; p++) {
          acquire(&p->lock);
          if (p->state == RUNNABLE && p->queue_level == MLFQ_Q3) {
            if (oldest == 0 || (int)(p->queue_enter_tick - oldest_tick) < 0 ||
                (p->queue_enter_tick == oldest_tick && p->pid < oldest_pid)) {
              oldest = p;
              oldest_tick = p->queue_enter_tick;
              oldest_pid = p->pid;
            }
          }
          release(&p->lock);
        }

        if (oldest != 0) {
          acquire(&oldest->lock);
          // Recheck after concurrent CPUs may have changed state.
          if (oldest->state == RUNNABLE && oldest->queue_level == MLFQ_Q3 &&
              oldest->pid == oldest_pid &&
              oldest->queue_enter_tick == oldest_tick) {
            oldest->waiting_ticks = 0; // Stop waiting
            oldest->state = RUNNING;
            c->proc = oldest;
            swtch(&c->context, &oldest->context);
            mycpu()->intena = 0;
            c->proc = 0;
            found = 1;
          }
          release(&oldest->lock);
          if (!found)
            goto rescan;
        }
        continue;
      }

      for (int step = 0; step < NPROC; step++) {
        int index = step; // Default order
        if (level == MLFQ_Q1) {
          index = (last_rr + 1 + step) % NPROC;
        }

        p = &proc[index]; // Select process slot
        acquire(&p->lock);

        if (p->queue_level == level && p->state == RUNNABLE) {
          // Remember RR position
          if (level == MLFQ_Q1) {
            last_rr = index;
            p->quantum_ticks = 0; // New RR slice
          }
          // Switch to chosen process.  It is the process's job
          // to release its lock and then reacquire it
          // before jumping back to us.
          p->waiting_ticks = 0; // Stop waiting
          p->state = RUNNING;
          c->proc = p;

          swtch(&c->context, &p->context);

          // Don't re-enable interrupts on release.
          mycpu()->intena = 0;

          // Process is done running for now.
          // It should have changed its p->state before coming back.
          c->proc = 0;
          found = 1;
        }
        release(&p->lock);

        if (found)
          break; // Stop searching
      }
    }

#else

    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        p->state = RUNNING;
        c->proc = p;
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }

#endif

    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->waiting_ticks = 0; // Fresh wait after yield
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->waiting_ticks = 0; // Sleeping is not waiting
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
#ifdef SCHEDULER_CFS
        uint64 min_v = get_min_vruntime();
        if (p->vruntime < min_v)
          p->vruntime = min_v;
#endif
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
#ifdef SCHED_MLFQ
    printk("%d %s %s q=%d wait=%d burst=%d conf=%d\n", p->pid, state, p->name,
           p->queue_level, p->waiting_ticks, p->burst_time, p->confidence);
#else
    printk("%d %s %s\n", p->pid, state, p->name);
#endif

 #ifdef SCHEDULER_CFS
    printf("%d %s %s nice=%d vrun=%ld", p->pid, state, p->name, p->nice, p->vruntime);
#else
    printf("%d %s %s", p->pid, state, p->name);
#endif
    printf("\n");
  }
}

int
getprocs(uint64 user_buf, int max)
{
  _Static_assert(NPROC * sizeof(struct pinfo) <= PGSIZE,
                 "getprocs buffer exceeds one page");
  if (max <= 0 || user_buf == 0)
    return -1;

  // تخصیص یک صفحه ۴ کیلوبایتی به جای آرایه روی پشته (برای جلوگیری از سرریز پشته هسته)
  struct pinfo *kbuf = (struct pinfo *)kalloc();
  if (kbuf == 0)
    return -1;

  int count = 0;
  struct proc *p;

  acquire(&wait_lock);
  for (p = proc; p < &proc[NPROC] && count < max; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED) {
      kbuf[count].pid = p->pid;
      kbuf[count].ppid = (p->parent) ? p->parent->pid : 0;
      kbuf[count].state = p->state;
      kbuf[count].sz = p->sz;
      safestrcpy(kbuf[count].name, p->name, sizeof(kbuf[count].name));
      kbuf[count].queue_level = p->queue_level;
      kbuf[count].waiting_ticks = p->waiting_ticks;
      kbuf[count].burst_time = p->burst_time;
      kbuf[count].confidence = p->confidence;
      count++;
    }
    release(&p->lock);
  }
  release(&wait_lock);

  struct proc *cur = myproc();
  if (copyout(cur->pagetable, cur->sz, user_buf, (char *)kbuf,
              count * sizeof(struct pinfo)) < 0) {
    kfree(kbuf);
    return -1;
  }

  kfree(kbuf);
  return count;
}

int
setnice(int pid, int nice)
{
  if(nice < -20 || nice > 19)
    return -1;

  struct proc *p;
  for(p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state != UNUSED && p->pid == pid){
      p->nice = nice;
      p->weight = prio_to_weight[nice + 20];
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

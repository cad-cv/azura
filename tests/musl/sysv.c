// System V shared memory, semaphores and message queues: life cycle,
// permissions, blocking, undo, removal under a sleeper and timeouts.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAILS(call, code) assert((call) == -1 && errno == (code))
#define SPAWN(body) ({ int pid_ = fork(); assert(pid_ >= 0); if (!pid_) { body; _exit(0); } pid_; })
union semun { int val; struct semid_ds *buf; unsigned short *array; };

static void join(int pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
}

static void nap(void) { nanosleep(&(struct timespec){0, 30000000}, NULL); }
static void nothing(int sig) { (void)sig; }

static void memory(void)
{
    struct shmid_ds d;
    int id = shmget(0x1234, 10000, IPC_CREAT | IPC_EXCL | 0600);
    assert(id >= 0 && shmget(0x1234, 0, 0) == id);
    FAILS(shmget(0x1234, 10, IPC_CREAT | IPC_EXCL), EEXIST);
    FAILS(shmget(0x1234, 20000, 0), EINVAL);
    FAILS(shmget(0x9999, 10, 0), ENOENT);
    FAILS(shmget(IPC_PRIVATE, 0, 0600), EINVAL);
    char *p = shmat(id, NULL, 0), *r = shmat(id, NULL, SHM_RDONLY);
    assert(p != (void *)-1 && r != (void *)-1 && p != r);
    join(SPAWN(assert(!p[8192]); p[8192] = 'k'; assert(!shmdt(r))));
    assert(r[8192] == 'k' && !shmctl(id, IPC_STAT, &d));
    assert(d.shm_nattch == 2 && d.shm_segsz == 10000 && d.shm_cpid == getpid() && d.shm_perm.__key == 0x1234);
    FAILS(mprotect(r, 4096, PROT_READ | PROT_WRITE), EACCES);
    FAILS((long)shmat(id, p + 1, 0), EINVAL);
    FAILS((long)shmat(id, p, 0), EINVAL);
    assert(shmat(id, p, SHM_REMAP) == p && p[8192] == 'k');
    // Another user may neither attach nor remove it.
    join(SPAWN(assert(!setgid(7) && !setuid(7)); FAILS((long)shmat(id, NULL, 0), EACCES);
               FAILS(shmctl(id, IPC_RMID, NULL), EPERM); FAILS(shmctl(id, IPC_STAT, &d), EACCES)));
    d.shm_perm.mode = 0644;
    assert(!shmctl(id, IPC_SET, &d));
    join(SPAWN(assert(!setgid(7) && !setuid(7)); assert(shmat(id, NULL, SHM_RDONLY) != (void *)-1);
               FAILS((long)shmat(id, NULL, 0), EACCES)));
    // A removed segment lives until its last detach.
    assert(!shmctl(id, IPC_RMID, NULL) && p[8192] == 'k');
    FAILS(shmget(0x1234, 0, 0), ENOENT);
    assert(!shmctl(id, IPC_STAT, &d) && (d.shm_perm.mode & 01000));
    assert(!shmdt(p) && !shmdt(r));
    FAILS(shmctl(id, IPC_STAT, &d), EINVAL);
    FAILS(shmdt(p), EINVAL);
}

static void semaphores(void)
{
    struct sembuf down = {0, -1, 0}, up = {0, 1, 0}, zero = {1, 0, 0};
    struct semid_ds d;
    unsigned short v[3] = {0, 1, 5};
    int id = semget(IPC_PRIVATE, 3, 0600);
    assert(id >= 0 && !semctl(id, 0, SETALL, (union semun){.array = v}));
    assert(semctl(id, 2, GETVAL) == 5 && !semctl(id, 0, IPC_STAT, (union semun){.buf = &d}) && d.sem_nsems == 3);
    FAILS(semop(id, &(struct sembuf){0, -1, IPC_NOWAIT}, 1), EAGAIN);
    FAILS(semop(id, &(struct sembuf){3, -1, 0}, 1), EFBIG);
    FAILS(semop(id, NULL, 1), EFAULT);
    // All or nothing: the first operation is undone while the second waits.
    struct sembuf both[2] = {{2, -5, 0}, {0, -1, 0}};
    int pid = SPAWN(assert(!semop(id, both, 2)));
    while (semctl(id, 0, GETNCNT) != 1)
        nap();
    assert(semctl(id, 2, GETVAL) == 5 && !semop(id, &up, 1));
    join(pid);
    assert(!semctl(id, 2, GETVAL) && !semctl(id, 0, GETVAL));
    pid = SPAWN(assert(!semop(id, &zero, 1)));
    while (semctl(id, 1, GETZCNT) != 1)
        nap();
    assert(!semctl(id, 1, SETVAL, (union semun){.val = 0}));
    join(pid);
    // SEM_UNDO gives the count back when the holder dies.
    assert(!semop(id, &up, 1));
    pid = SPAWN(assert(!semop(id, &(struct sembuf){0, -1, SEM_UNDO}, 1)); pause());
    while (semctl(id, 0, GETVAL))
        nap();
    assert(semctl(id, 0, GETPID) == pid && !kill(pid, SIGKILL));
    assert(!semop(id, &down, 1) && waitpid(pid, NULL, 0) == pid);
    struct timespec limit = {0, 50000000}, a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    FAILS(semtimedop(id, &down, 1, &limit), EAGAIN);
    clock_gettime(CLOCK_MONOTONIC, &b);
    assert((b.tv_sec - a.tv_sec) * 1000000000 + b.tv_nsec - a.tv_nsec >= 50000000);
    // A signal ends the call even with SA_RESTART.
    struct sigaction sa = {.sa_handler = nothing, .sa_flags = SA_RESTART};
    pid = SPAWN(assert(!sigaction(SIGUSR1, &sa, NULL)); FAILS(semop(id, &down, 1), EINTR));
    while (semctl(id, 0, GETNCNT) != 1)
        nap();
    assert(!kill(pid, SIGUSR1));
    join(pid);
    pid = SPAWN(FAILS(semop(id, &down, 1), EIDRM));
    while (semctl(id, 0, GETNCNT) != 1)
        nap();
    assert(!semctl(id, 0, IPC_RMID));
    join(pid);
    FAILS(semop(id, &up, 1), EINVAL);
}

struct note { long type; char text[4096]; };

static void messages(void)
{
    static struct note n;
    struct msqid_ds d;
    int id = msgget(0x77, IPC_CREAT | 0600);
    assert(id >= 0 && msgget(0x77, 0) == id);
    for (int i = 1; i <= 4; i++) {
        n.type = i % 3 + 1;
        n.text[0] = (char)('0' + i);
        assert(!msgsnd(id, &n, i, 0));
    }
    assert(!msgctl(id, IPC_STAT, &d) && d.msg_qnum == 4 && d.msg_lspid == getpid());
    assert(msgrcv(id, &n, 100, 3, 0) == 2 && n.type == 3 && n.text[0] == '2');
    assert(msgrcv(id, &n, 100, -2, 0) == 3 && n.type == 1 && n.text[0] == '3');
    assert(msgrcv(id, &n, 100, 2, MSG_EXCEPT | IPC_NOWAIT) == -1 && errno == ENOMSG);
    FAILS(msgrcv(id, &n, 0, 0, 0), E2BIG);
    assert(msgrcv(id, &n, 0, 0, MSG_NOERROR) == 0 && n.type == 2);
    assert(msgrcv(id, &n, 100, 0, 0) == 4 && n.text[0] == '4');
    FAILS(msgrcv(id, &n, 100, 0, IPC_NOWAIT), ENOMSG);
    n.type = 0;
    FAILS(msgsnd(id, &n, 1, 0), EINVAL);
    int pid = SPAWN(static struct note m; assert(msgrcv(id, &m, sizeof m.text, 9, 0) == 4096 && m.text[4095] == 'e'));
    nap();
    n.type = 9;
    n.text[4095] = 'e';
    assert(!msgsnd(id, &n, 4096, 0));
    join(pid);
    // Fill the queue, then a sender waits for room.
    while (!msgsnd(id, &n, 4096, IPC_NOWAIT)) {}
    assert(errno == EAGAIN && !msgctl(id, IPC_STAT, &d) && d.msg_qnum == d.msg_qbytes / 4096);
    pid = SPAWN(n.text[0] = 'L'; assert(!msgsnd(id, &n, 4096, 0)));
    nap();
    for (unsigned long i = 0; i <= d.msg_qnum; i++)
        assert(msgrcv(id, &n, 4096, 0, 0) == 4096 && (n.text[0] == 'L') == (i == d.msg_qnum));
    join(pid);
    pid = SPAWN(FAILS(msgrcv(id, &n, 4096, 0, 0), EIDRM));
    nap();
    assert(!msgctl(id, IPC_RMID, NULL));
    join(pid);
    FAILS(msgget(0x77, 0), ENOENT);
}

int main(void)
{
    memory();
    semaphores();
    messages();
    puts("sysv ok");
}

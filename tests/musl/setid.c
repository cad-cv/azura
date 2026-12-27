// Set-user-ID and set-group-ID programs: IDs, capabilities, AT_SECURE,
// no_new_privs, nosuid mounts and dumpable. The program runs copies of itself.
#include "cred.h"
#include <sys/auxv.h>

static void copy(const char *to, unsigned mode, unsigned uid, unsigned gid)
{
    static char buf[65536];
    int in = open("/bin/setid", O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0700);
    CHECK(in >= 0 && out >= 0);
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0)
        CHECK(write(out, buf, n) == n);
    CHECK(!n && !close(in) && !close(out) && !chown(to, uid, gid) && !chmod(to, mode));
}

static char want[8][16];
static const char *program;
static void launch(void)
{
    execl(program, program, want[0], want[1], want[2], want[3], want[4], NULL);
    CHECK(0);
}

// Expected effective and saved IDs, AT_SECURE and whether it holds root's power.
static int run(const char *path, unsigned uid, unsigned euid, unsigned egid, int secure, int power)
{
    program = path;
    snprintf(want[0], 16, "%u", uid);
    snprintf(want[1], 16, "%u", euid);
    snprintf(want[2], 16, "%u", egid);
    snprintf(want[3], 16, "%d", secure);
    snprintf(want[4], 16, "%d", power);
    return as_user(uid, uid, NULL, 0, launch);
}

static void no_new(void)
{
    DENY(prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0), EINVAL);
    CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    launch();
}

static void stranger(void) // not in group 500
{
    DENY(execl("/tmp/s/closed", "x", NULL), EACCES);
}

int main(int argc, char **argv)
{
    if (argc == 6) {
        unsigned r, e, s, uid = atoi(argv[1]), euid = atoi(argv[2]), egid = atoi(argv[3]);
        struct caps c;
        CHECK(!getresuid(&r, &e, &s) && r == uid && e == euid && s == euid);
        CHECK(!getresgid(&r, &e, &s) && r == uid && e == egid && s == egid);
        CHECK(getauxval(AT_UID) == uid && getauxval(AT_EUID) == euid && getauxval(AT_EGID) == egid);
        CHECK((int)getauxval(AT_SECURE) == atoi(argv[4]));
        CHECK(prctl(PR_GET_DUMPABLE) == !atoi(argv[4]));
        CHECK(!caps(0, &c) && !!c.effective == atoi(argv[5]) && !!c.permitted == atoi(argv[5]));
        if (atoi(argv[5])) {
            // Drop for a moment, return through the saved ID, then for good.
            CHECK(!seteuid(uid) && !caps(0, &c) && !c.effective && c.permitted);
            DENY(chroot("/"), EPERM);
            CHECK(!seteuid(0) && !chroot("/"));
            CHECK(!setuid(uid));
            DENY(setuid(0), EPERM);
        }
        return 0;
    }
    umask(0);
    CHECK(!mkdir("/tmp/s", 0755));
    copy("/tmp/s/plain", 0755, 0, 0);
    copy("/tmp/s/root", 04755, 0, 0);
    copy("/tmp/s/user", 04755, 1001, 0);
    copy("/tmp/s/group", 02755, 0, 500);
    copy("/tmp/s/locking", 02745, 0, 500); // without group execute it means nothing
    copy("/tmp/s/secret", 0711, 0, 0);
    copy("/tmp/s/closed", 04750, 0, 500);
    CHECK(!run("/tmp/s/plain", 1000, 1000, 1000, 0, 0));
    CHECK(!run("/tmp/s/root", 1000, 0, 1000, 1, 1));
    CHECK(!run("/tmp/s/user", 1000, 1001, 1000, 1, 0));
    CHECK(!run("/tmp/s/group", 1000, 1000, 500, 1, 0));
    CHECK(!run("/tmp/s/locking", 1000, 1000, 1000, 0, 0));
    CHECK(!as_user(1000, 1000, NULL, 0, stranger));
    program = "/tmp/s/root";
    snprintf(want[1], 16, "1000"), snprintf(want[2], 16, "1000");
    snprintf(want[3], 16, "0"), snprintf(want[4], 16, "0");
    CHECK(!as_user(1000, 1000, NULL, 0, no_new));
    CHECK(!mkdir("/tmp/m", 0755) && !mount("tmpfs", "/tmp/m", "tmpfs", MS_NOSUID, NULL));
    copy("/tmp/m/root", 04755, 0, 0);
    CHECK(!run("/tmp/m/root", 1000, 1000, 1000, 0, 0));
    CHECK(!unlink("/tmp/m/root") && !umount("/tmp/m"));
    clean("/tmp/s");
    clean("/tmp/m");
    puts("setid ok");
}

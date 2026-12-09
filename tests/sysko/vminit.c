/* vminit.c - PID 1 of the anywin --sys-to-ko virtual machine test.
 *
 * A static initramfs program, deliberately without a userspace: it mounts
 * nothing but what the dmesg read needs, loads the two modules with
 * finit_module(2), reads the kernel log with syslog(2), checks the markers
 * the shim and the translated driver must have written, unloads both with
 * delete_module(2) and powers the machine off. Busybox, modprobe and insmod
 * do not exist here; the kernel interface is used directly, which is also
 * the point of the test: the module contract is between the module and the
 * kernel, nothing else.
 *
 * Three stages, each assertion reading the log after syslog(READ_CLEAR)
 * so a stage only ever sees its own markers:
 *   1. repeated load/run/unload cycles on all VM CPUs;
 *   2. two translated drivers against one shim: sequentially (both run,
 *      the shim resets between them) and concurrently (two threads race
 *      their init; the shim's claim rejects one with -EBUSY; a duplicate
 *      shim load refuses with -EEXIST);
 *   3. one final full sequence with every documented marker.
 *
 * Built statically on the host and only run inside the microVM: no kernel
 * code ever runs on the host.
 */
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>
#include <syscall.h>
#include <unistd.h>

#define SYSLOG_READ_CLEAR 4
#define RB_POWER_OFF 0x4321fedc
#define CYCLES 3

static int klog(char *buf, int n)
{
    long r = syscall(SYS_syslog, SYSLOG_READ_CLEAR, buf, n - 1);
    if (r < 0)
        return -1;
    buf[r < n - 1 ? r : n - 1] = 0;
    return (int)r;
}

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
    syscall(SYS_nanosleep, &ts, NULL);
}

static long load_raw(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -ENOENT;
    long r = syscall(SYS_finit_module, fd, "", 0);
    close(fd);
    /* the raw syscall wrapper reports -1 with errno: normalize */
    return r == 0 ? 0 : -errno;
}

static void out(const char *s)
{
    (void)!write(1, s, strlen(s));
}

static void report(const char *what, long r)
{
    char buf[160];
    size_t n = 0;
    const char *pre = "sysko-vm: ";
    for (const char *q = pre; *q; q++)
        buf[n++] = *q;
    for (const char *q = what; *q; q++)
        buf[n++] = *q;
    const char *mid = " returned -";
    for (const char *q = mid; *q; q++)
        buf[n++] = *q;
    unsigned long un = (unsigned long)(r < 0 ? -r : r);
    char num[24];
    int p = (int)sizeof num;
    num[--p] = 0;
    do {
        num[--p] = (char)('0' + un % 10);
        un /= 10;
    } while (un);
    for (const char *q = &num[p]; *q; q++)
        buf[n++] = *q;
    int ee = *__errno_location();
    buf[n++] = ' ';
    if (ee) {
        char num2[12];
        int p2 = (int)sizeof num2;
        num2[--p2] = 0;
        do {
            num2[--p2] = (char)('0' + ee % 10);
            ee /= 10;
        } while (ee);
        for (const char *q = &num2[p2]; *q; q++)
            buf[n++] = *q;
    } else
        buf[n++] = '0';
    buf[n++] = '\n';
    write(1, buf, n);
}

static long insmod(const char *path)
{
    long r = load_raw(path);
    if (r != 0) {
        out("sysko-vm: the module load system call rejected ");
        out(path);
        out("\n");
        report(path, r);
        return r;
    }
    out("sysko-vm: insmod ");
    out(path);
    out(" ok\n");
    return 0;
}

static long rmmod(const char *name)
{
    long r = syscall(SYS_delete_module, name, 0);
    if (r != 0) {
        report(name, r);
        return r;
    }
    out("sysko-vm: rmmod ");
    out(name);
    out(" ok\n");
    return 0;
}

/* find every needle in the log */
static int find_all(const char *log, const char *const *needles)
{
    for (int i = 0; needles[i]; i++)
        if (!strstr(log, needles[i]))
            return 0;
    return 1;
}

static char log_stage[1 << 20];

static int check(const char *stage, const char *const *needles, int *fails)
{
    klog(log_stage, sizeof log_stage);
    if (!find_all(log_stage, needles)) {
        out("sysko-vm: FAIL the ");
        out(stage);
        out(" markers are missing or wrong\n");
        out(log_stage);
        (*fails)++;
        return 0;
    }
    return 1;
}

static const char *after_load[] = {
    "anywin: ntk shim loaded",
    "anywin-sysko-probe: path=\\Registry",
    "anywin-sysko-probe: ansi=ansi-string-ok",
    "anywin-sysko-probe: stack=12345678",
    "anywin-sysko-probe: ksd=",
    "anywin-sysko-probe: DriverEntry ok: counter=42 pool=1 sum=",
    NULL,
};
static const char *after_unload[] = {
    "anywin-sysko-probe: unload reached",
    "anywin: ntk shim unloaded",
    NULL,
};

/* one full load, run and unload pass; returns the sum of its failures */
static int cycle(const char *probe_ko, const char *probe_name)
{
    int f = 0;
    if (insmod("/awnt.ko") != 0)
        f++;
    if (insmod(probe_ko) != 0)
        f++;
    check("load", after_load, &f);
    if (rmmod(probe_name) != 0)
        f++;
    if (rmmod("awnt") != 0)
        f++;
    klog(log_stage, sizeof log_stage);
    if (!find_all(log_stage, after_unload)) {
        out("sysko-vm: FAIL the unload markers are missing\n");
        out(log_stage);
        f++;
    }
    sleep_ms(100);
    return f;
}

struct loadjob {
    const char *path;
    long rc;
};

static void *loader(void *arg)
{
    struct loadjob *j = arg;
    j->rc = load_raw(j->path);
    return arg;
}

int main(void)
{
    /* modules print through the shim, which prefixes its own lines; the
     * markers here are the contract between the VM test and the modules */
    int fails = 0;

    out("sysko-vm: stage 1: repeated cycles\n");
    for (int i = 0; i < CYCLES && fails == 0; i++)
        fails += cycle("/probe.ko", "probe");

    out("sysko-vm: stage 2: a second translated driver and a race on the shim\n");
    klog(log_stage, sizeof log_stage);
    if (insmod("/awnt.ko") != 0)
        fails++;
    else {
        /* sequentially: the shim must reset and accept the second driver */
        if (insmod("/probe_a.ko") != 0)
            fails++;
        if (rmmod("probe_a") != 0)
            fails++;
        if (insmod("/probe_b.ko") != 0)
            fails++;
        if (rmmod("probe_b") != 0)
            fails++;
        /* the sequential loads above already wrote their own
         * "DriverEntry ok"; drain the log now so the race stage can only
         * see a marker the race winner wrote itself */
        klog(log_stage, sizeof log_stage);
        /* concurrently: one of the two loads, the other must get -EBUSY */
        struct loadjob a = { "/probe_a.ko", 0 };
        struct loadjob b = { "/probe_b.ko", 0 };
        pthread_t ta, tb;
        if (pthread_create(&ta, NULL, loader, &a) != 0 ||
            pthread_create(&tb, NULL, loader, &b) != 0) {
            out("sysko-vm: FAIL the load race could not start\n");
            fails++;
        } else {
            void *rv;
            pthread_join(ta, &rv);
            pthread_join(tb, &rv);
            int ok = 0, busy = 0;
            const char *winner = NULL;
            if (a.rc == 0)
                ok++, winner = "probe_a";
            else if (a.rc == -EBUSY)
                busy++;
            else {
                report(a.path, a.rc);
                fails++;
            }
            if (b.rc == 0)
                ok++, winner = "probe_b";
            else if (b.rc == -EBUSY)
                busy++;
            else {
                report(b.path, b.rc);
                fails++;
            }
            if (ok != 1 || busy != 1 || !winner) {
                out("sysko-vm: FAIL the race did not admit exactly one driver\n");
                fails++;
            }
            /* the winner ran: its DriverEntry was called */
            klog(log_stage, sizeof log_stage);
            if (!strstr(log_stage, "anywin-sysko-probe: DriverEntry ok")) {
                out("sysko-vm: FAIL the race winner did not run\n");
                fails++;
            }
            if (rmmod(winner) != 0)
                fails++;
            /* a duplicate shim is refused, not accepted */
            long dup = load_raw("/awnt.ko");
            if (dup != -EEXIST) {
                report("second insmod of awnt", dup);
                fails++;
            }
            if (rmmod("awnt") != 0)
                fails++;
        }
    }

    out("sysko-vm: stage 3: final full sequence\n");
    fails += cycle("/probe.ko", "probe");

    if (fails)
        out("sysko-vm: FAIL\n");
    else
        out("sysko-vm: PASS\n");

    syscall(SYS_sync);
    /* reboot(2): LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_POWER_OFF */
    syscall(SYS_reboot, 0xfee1dead, 672274793, RB_POWER_OFF, 0);
    for (;;)
        pause();
}

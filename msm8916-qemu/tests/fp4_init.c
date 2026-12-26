/*
 * First program of the Fairphone 4 Linux test: looks for the
 * devices, reads and writes the storage and reports. fp4_linux.py knows what is
 * on it.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#define BLOCK   4096
#define SPAN    (1 << 20)

static int failures;

static void check(const char *name, int ok)
{
    printf("%s linux: %s\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
}

static void show(const char *path)
{
    char line[256];
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof(line), f)) {
        printf("%s: %s", path, line);
    }
    if (f) {
        fclose(f);
    }
}

static int count_cpus(void)
{
    return sysconf(_SC_NPROCESSORS_ONLN);
}

int main(void)
{
    static uint32_t buf[SPAN / 4] __attribute__((aligned(BLOCK)));
    int fd = -1, bad = 0;

    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("INIT\n");
    check("8 cores", count_cpus() == 8);
    for (int i = 0; i < 200 && access("/dev/sdb1", F_OK); i++) {
        usleep(100000);
    }
    show("/proc/partitions");
    check("storage units and partition",
          !access("/dev/sda", F_OK) && !access("/dev/sdb1", F_OK));

    /* O_DIRECT: from the device, not from memory */
    fd = open("/dev/sda", O_RDWR | O_DIRECT);
    if (fd >= 0 && pread(fd, buf, SPAN, SPAN) == SPAN) {
        for (int i = 0; i < SPAN / 4; i++) {
            bad += buf[i] != 0xa0000000u + SPAN / 4 + i;
        }
        check("reads 1 MiB", !bad);
    } else {
        check("reads 1 MiB", 0);
    }
    for (int i = 0; i < SPAN / 4; i++) {
        buf[i] = 0xb0000000u + i;
    }
    check("writes 1 MiB", fd >= 0 && pwrite(fd, buf, SPAN, 2 * SPAN) == SPAN &&
          !fsync(fd));
    check("translates the storage's addresses",
          !access("/sys/bus/platform/devices/1d84000.ufshc/iommu_group", F_OK));
    check("regulators of the always-on processor",
          !access("/sys/bus/platform/drivers/qcom-rpmh-regulator/"
                  "18200000.rsc:regulators-0", F_OK) &&
          !access("/sys/bus/platform/drivers/qcom-rpmh-regulator/"
                  "18200000.rsc:regulators-1", F_OK));
    bad = 0;
    for (int i = 0; i < 7; i++) {
        char path[64];

        snprintf(path, sizeof(path), "/sys/bus/spmi/devices/0-%02d/driver", i);
        bad += access(path, F_OK) != 0;
    }
    check("all 7 addresses of the power chips", !bad);
    show("/sys/kernel/debug/devices_deferred");
    printf(failures ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    sync();
    for (;;) {
        pause();
    }
}

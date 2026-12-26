/* Set the real-time clock's alarm three seconds ahead and wait for it */
#include <fcntl.h>
#include <linux/rtc.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

int main(void)
{
    int fd = open("/dev/rtc0", O_RDONLY);
    struct rtc_wkalrm a = { .enabled = 1 };
    struct pollfd p = { .fd = fd, .events = POLLIN };
    struct tm tm, *t;
    time_t now;

    if (fd < 0 || ioctl(fd, RTC_RD_TIME, &tm)) {
        perror("rtc0");
        return 1;
    }
    now = timegm(&tm) + 3;
    t = gmtime(&now);
    a.time.tm_sec = t->tm_sec;
    a.time.tm_min = t->tm_min;
    a.time.tm_hour = t->tm_hour;
    a.time.tm_mday = t->tm_mday;
    a.time.tm_mon = t->tm_mon;
    a.time.tm_year = t->tm_year;
    if (ioctl(fd, RTC_WKALM_SET, &a)) {
        perror("RTC_WKALM_SET");
        return 1;
    }
    if (poll(&p, 1, 10000) != 1) {
        puts("no alarm");
        return 1;
    }
    ioctl(fd, RTC_RD_TIME, &tm);
    printf("alarm after %d s\n", (int)(timegm(&tm) - now) + 3);
    return 0;
}

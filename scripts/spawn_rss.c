// spawn_rss <result file> <timeout s> <cmd...>
// to measure peak RSS on linux

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t timed_out = 0;
static pid_t child = 0;

static void on_alarm(int sig) {
    (void)sig;
    timed_out = 1;
    kill(child, SIGKILL);
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ((double)ts.tv_nsec / 1e9);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <result file> <timeout s> <cmd...>\n", argv[0]);
        return 2;
    }
    FILE* out = fopen(argv[1], "w");
    if (!out) {
        perror("spawn_rss: result file");
        return 2;
    }
    fcntl(fileno(out), F_SETFD, FD_CLOEXEC);
    signal(SIGALRM, on_alarm);

    const double start = now();
    child = fork();
    if (child < 0) {
        perror("spawn_rss: fork");
        return 2;
    }
    if (child == 0) {
        execv(argv[3], argv + 3);
        perror("spawn_rss: exec");
        _exit(127);
    }
    alarm((unsigned)strtoul(argv[2], NULL, 10));

    int status = 0;
    struct rusage usage;
    while (wait4(child, &status, 0, &usage) < 0) {
    }
    const double elapsed = now() - start;
    alarm(0);

    if (timed_out) {
        fputs("timeout\n", out);
    } else {
        fprintf(out, "%.9f %ld %d\n", elapsed, usage.ru_maxrss, status);
    }
    fclose(out);
    return 0;
}

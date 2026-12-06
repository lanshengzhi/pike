#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static double monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    perror("clock_gettime");
    exit(2);
  }
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: mini_rusage COMMAND [ARG ...]\n");
    return 2;
  }
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    perror("posix_spawn_file_actions_init");
    return 2;
  }
  if (posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null",
                                       O_WRONLY, 0) != 0 ||
      posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                       O_WRONLY, 0) != 0) {
    perror("posix_spawn_file_actions_addopen");
    posix_spawn_file_actions_destroy(&actions);
    return 2;
  }
  double start = monotonic_ms();
  pid_t pid;
  int spawn_rc = posix_spawnp(&pid, argv[1], &actions, NULL, &argv[1], environ);
  posix_spawn_file_actions_destroy(&actions);
  if (spawn_rc != 0) {
    fprintf(stderr, "posix_spawnp: %s\n", strerror(spawn_rc));
    return 2;
  }
  int status;
  struct rusage usage;
  if (wait4(pid, &status, 0, &usage) < 0) {
    perror("wait4");
    return 2;
  }
  double wall_ms = monotonic_ms() - start;
  int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  printf("{\"rc\":%d,\"wall_ms\":%.3f,\"maxrss_kb\":%ld,\"utime_ms\":%.3f,\"stime_ms\":%.3f}\n",
         rc, wall_ms, usage.ru_maxrss,
         (double)usage.ru_utime.tv_sec * 1000.0 + (double)usage.ru_utime.tv_usec / 1000.0,
         (double)usage.ru_stime.tv_sec * 1000.0 + (double)usage.ru_stime.tv_usec / 1000.0);
  return 0;
}

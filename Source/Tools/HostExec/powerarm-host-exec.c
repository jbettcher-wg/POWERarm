// SPDX-License-Identifier: MIT
/*
 * powerarm-host-exec / powerarm-host-shell:
 * Native host execution escape from inside an AArch64 POWERarm guest.
 *
 * Because POWERarm's ExecveHandler hands any unshadowed native host ELF
 * directly to the host kernel via execveat(2), invoking this native binary
 * from an emulated guest immediately transitions the process back to the host's
 * real root filesystem, native architecture (ppc64le), and native toolchain
 * in ~0.15 ms -- with no SSH, no socket proxy, and full TTY/pipe/cwd/pgid
 * preservation.
 *
 * Two entry points share this binary:
 *   1. powerarm-host-exec [--] <program> [args...]
 *      Scrubs guest-only environment variables and execvp()s <program> on the
 *      host PATH.
 *   2. powerarm-host-shell [shell-args...]   (symlink to powerarm-host-exec)
 *      Drop-in $SHELL replacement for emulated IDEs and agent harnesses:
 *      resolves the user's real host login shell (pw_shell or /bin/bash) and
 *      execv()s it with all arguments intact (-c, -i, -l, scripts).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool is_shell_invocation(const char* argv0, bool* is_login) {
  *is_login = false;
  if (!argv0 || !*argv0) {
    return false;
  }
  const char* base = strrchr(argv0, '/');
  base = base ? (base + 1) : argv0;
  if (*base == '-') {
    *is_login = true;
    ++base;
  }
  return strcmp(base, "powerarm-host-shell") == 0;
}

static bool path_entry_is_guest(const char* entry, size_t len) {
  if (len == 0) {
    return false;
  }
  // Drop entries pointing into a POWERarm RootFS or overlay directory.
  const char needle[] = "/powerarm/RootFS/";
  const size_t nlen = sizeof(needle) - 1;
  if (len >= nlen && memmem(entry, len, needle, nlen) != NULL) {
    return true;
  }
  return false;
}

static void scrub_colon_list(const char* var_name) {
  const char* raw = getenv(var_name);
  if (!raw || !*raw) {
    return;
  }
  size_t raw_len = strlen(raw);
  char* out = malloc(raw_len + 1);
  if (!out) {
    return;
  }
  size_t out_len = 0;
  const char* p = raw;
  while (*p) {
    const char* colon = strchr(p, ':');
    size_t seg_len = colon ? (size_t)(colon - p) : strlen(p);
    if (!path_entry_is_guest(p, seg_len)) {
      if (out_len > 0) {
        out[out_len++] = ':';
      }
      memcpy(out + out_len, p, seg_len);
      out_len += seg_len;
    }
    if (!colon) {
      break;
    }
    p = colon + 1;
  }
  out[out_len] = '\0';
  if (out_len == 0) {
    unsetenv(var_name);
  } else {
    setenv(var_name, out, 1);
  }
  free(out);
}

static const char* resolve_real_host_shell(void) {
  const char* override_sh = getenv("POWERARM_HOST_REAL_SHELL");
  if (override_sh && override_sh[0] == '/' && access(override_sh, X_OK) == 0) {
    bool dummy = false;
    if (!is_shell_invocation(override_sh, &dummy)) {
      return override_sh;
    }
  }
  struct passwd* pw = getpwuid(getuid());
  if (pw && pw->pw_shell && pw->pw_shell[0] == '/' && access(pw->pw_shell, X_OK) == 0) {
    bool dummy = false;
    if (!is_shell_invocation(pw->pw_shell, &dummy)) {
      return pw->pw_shell;
    }
  }
  if (access("/bin/bash", X_OK) == 0) {
    return "/bin/bash";
  }
  if (access("/usr/bin/bash", X_OK) == 0) {
    return "/usr/bin/bash";
  }
  return "/bin/sh";
}

static void scrub_guest_env(const char* real_shell) {
  unsetenv("POWERARM_PORTABLE");
  unsetenv("POWERARM_EXECVEFD");
  unsetenv("POWERARM_SECCOMPFD");

  const char* preload = getenv("LD_PRELOAD");
  if (preload && (strstr(preload, "MangoHud") != NULL || strstr(preload, "/RootFS/") != NULL)) {
    unsetenv("LD_PRELOAD");
  }

  scrub_colon_list("LD_LIBRARY_PATH");
  scrub_colon_list("PATH");

  const char* cur_shell = getenv("SHELL");
  bool dummy = false;
  if (!cur_shell || !*cur_shell || is_shell_invocation(cur_shell, &dummy)) {
    setenv("SHELL", real_shell, 1);
  }
}

static void print_help(FILE* out) {
  fprintf(out,
          "Usage:\n"
          "  powerarm-host-exec [--] <program> [args...]\n"
          "  powerarm-host-shell [shell-args...]\n\n"
          "Execute <program> or the user's login shell natively on the host\n"
          "from inside an emulated POWERarm AArch64 guest process.\n");
}

int main(int argc, char** argv) {
  const char* real_shell = resolve_real_host_shell();
  bool login_shell = false;
  const bool as_shell = is_shell_invocation(argc > 0 ? argv[0] : NULL, &login_shell);

  scrub_guest_env(real_shell);

  if (as_shell) {
    char** sh_argv = calloc((size_t)argc + 2, sizeof(char*));
    if (!sh_argv) {
      perror("powerarm-host-shell: calloc");
      return 127;
    }
    const char* slash = strrchr(real_shell, '/');
    const char* sh_base = slash ? (slash + 1) : real_shell;
    char login_arg0[64];
    if (login_shell) {
      snprintf(login_arg0, sizeof(login_arg0), "-%s", sh_base);
      sh_argv[0] = login_arg0;
    } else {
      sh_argv[0] = (char*)(uintptr_t)real_shell;
    }
    for (int i = 1; i < argc; ++i) {
      sh_argv[i] = argv[i];
    }
    sh_argv[argc] = NULL;
    execv(real_shell, sh_argv);
    fprintf(stderr, "powerarm-host-shell: exec %s: %s\n", real_shell, strerror(errno));
    return 127;
  }

  if (argc < 2) {
    print_help(stderr);
    return 2;
  }
  if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
    print_help(stdout);
    return 0;
  }
  if (strcmp(argv[1], "--version") == 0) {
    printf("powerarm-host-exec\n");
    return 0;
  }

  int idx = 1;
  if (strcmp(argv[idx], "--") == 0) {
    ++idx;
    if (idx >= argc) {
      print_help(stderr);
      return 2;
    }
  }

  execvp(argv[idx], &argv[idx]);
  fprintf(stderr, "powerarm-host-exec: %s: %s\n", argv[idx], strerror(errno));
  return errno == ENOENT ? 127 : 126;
}

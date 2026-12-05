#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define SD_DEST "org.freedesktop.systemd1"
#define SD_PATH "/org/freedesktop/systemd1"
#define SD_MGR  "org.freedesktop.systemd1.Manager"
#define DBUS_DEST "org.freedesktop.DBus"
#define DBUS_PATH "/org/freedesktop/DBus"
#define DBUS_IFACE "org.freedesktop.DBus"

typedef struct {
  char *k;
  char *v;
} env_item;

typedef struct {
  env_item *items;
  size_t len;
  size_t cap;
} env_list;

static const char *const SESSION_SPECIFIC[] = {
  "XDG_SEAT", "XDG_SEAT_PATH", "XDG_SESSION_ID", "XDG_SESSION_PATH", "XDG_VTNR", NULL
};
static const char *const ALWAYS_UNSET[] = {
  "DISPLAY", "WAYLAND_DISPLAY",
  "XDG_SEAT", "XDG_SEAT_PATH", "XDG_SESSION_ID", "XDG_SESSION_PATH", "XDG_VTNR", NULL
};
static const char *const ALWAYS_EXPORT[] = {
  "PATH", "XDG_CURRENT_DESKTOP", "XDG_MENU_PREFIX",
  "XDG_SESSION_DESKTOP", "XDG_SESSION_CLASS", "XDG_SESSION_TYPE", NULL
};
static const char *const NEVER_EXPORT[] = {
  "PWD", "LS_COLORS", "INVOCATION_ID", "SHLVL", "SHELL",
  "TERM", "COLORTERM", "TERM_SESSION_TYPE", "NOTIFY_SOCKET",
  "XDG_SEAT", "XDG_SEAT_PATH", "XDG_SESSION_ID", "XDG_SESSION_PATH", "XDG_VTNR", NULL
};
static const char *const ALWAYS_CLEANUP[] = {
  "DISPLAY", "LANG", "PATH", "WAYLAND_DISPLAY", "XCURSOR_SIZE", "XCURSOR_THEME",
  "XDG_CURRENT_DESKTOP", "XDG_MENU_PREFIX", "XDG_SESSION_DESKTOP",
  "XDG_SESSION_CLASS", "XDG_SESSION_TYPE", "NOTIFY_SOCKET",
  "XDG_SEAT", "XDG_SEAT_PATH", "XDG_SESSION_ID", "XDG_SESSION_PATH", "XDG_VTNR", NULL
};
static const char *const NEVER_CLEANUP[] = {
  "SSH_AGENT_LAUNCHER", "SSH_AUTH_SOCK", "SSH_AGENT_PID", NULL
};

static bool in_set(const char *k, const char *const *set) {
  for (size_t i = 0; set[i]; i++)
    if (strcmp(k, set[i]) == 0) return true;
  return false;
}

static bool valid_varname(const char *k) {
  if (!k || !k[0]) return false;
  if (!(isalpha((unsigned char)k[0]) || k[0] == '_')) return false;
  for (const char *p = k + 1; *p; p++)
    if (!(isalnum((unsigned char)*p) || *p == '_')) return false;
  return true;
}

static void env_free(env_list *e) {
  for (size_t i = 0; i < e->len; i++) {
    free(e->items[i].k);
    free(e->items[i].v);
  }
  free(e->items);
  e->items = NULL;
  e->len = e->cap = 0;
}

static const char *env_get(const env_list *e, const char *k) {
  for (size_t i = 0; i < e->len; i++)
    if (strcmp(e->items[i].k, k) == 0) return e->items[i].v;
  return NULL;
}

static void env_set(env_list *e, const char *k, const char *v) {
  for (size_t i = 0; i < e->len; i++) {
    if (strcmp(e->items[i].k, k) == 0) {
      free(e->items[i].v);
      e->items[i].v = strdup(v);
      return;
    }
  }
  if (e->len == e->cap) {
    e->cap = e->cap ? e->cap * 2 : 64;
    e->items = realloc(e->items, e->cap * sizeof(*e->items));
  }
  e->items[e->len].k = strdup(k);
  e->items[e->len].v = strdup(v);
  e->len++;
}

static void env_add_kv(env_list *e, const char *kv) {
  const char *eq = strchr(kv, '=');
  if (!eq || eq == kv) return;
  char *k = strndup(kv, (size_t)(eq - kv));
  if (valid_varname(k) && strcmp(k, "_") != 0) env_set(e, k, eq + 1);
  free(k);
}

static const char *runtime_dir(void) {
  const char *r = getenv("XDG_RUNTIME_DIR");
  if (r && r[0]) return r;
  static char buf[64];
  snprintf(buf, sizeof(buf), "/run/user/%u", (unsigned)getuid());
  return buf;
}

static void uwsm_path(char *buf, size_t n, const char *file) {
  snprintf(buf, n, "%s/uwsm/%s", runtime_dir(), file);
}

static void ensure_uwsm_dir(void) {
  char dir[256];
  snprintf(dir, sizeof(dir), "%s/uwsm", runtime_dir());
  mkdir(dir, 0700);
}

static int write_nul_env(const char *path, const env_list *e) {
  FILE *f = fopen(path, "wb");
  if (!f) return -errno;
  for (size_t i = 0; i < e->len; i++) {
    if (i > 0) fputc('\0', f);
    fprintf(f, "%s=%s", e->items[i].k, e->items[i].v);
  }
  fclose(f);
  return 0;
}

static bool read_nul_env(const char *path, env_list *e, bool unlink_after) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  struct stat st;
  if (fstat(fd, &st) < 0 || st.st_size <= 0) {
    close(fd);
    if (unlink_after) unlink(path);
    return false;
  }
  char *buf = malloc((size_t)st.st_size + 1);
  ssize_t n = read(fd, buf, (size_t)st.st_size);
  close(fd);
  if (unlink_after) unlink(path);
  if (n <= 0) {
    free(buf);
    return false;
  }
  buf[n] = '\0';
  size_t off = 0;
  while (off < (size_t)n) {
    if (buf[off]) env_add_kv(e, buf + off);
    off += strlen(buf + off) + 1;
  }
  free(buf);
  return e->len > 0;
}

static void append_cleanup_list(const char *path, char **names, size_t n, bool skip_always) {
  env_list seen = {0};
  FILE *f = fopen(path, "r");
  if (f) {
    char line[256];
    while (fgets(line, sizeof(line), f)) {
      line[strcspn(line, "\r\n")] = '\0';
      if (valid_varname(line)) env_set(&seen, line, "1");
    }
    fclose(f);
  }
  for (size_t i = 0; i < n; i++) {
    if (!valid_varname(names[i])) continue;
    if (in_set(names[i], NEVER_CLEANUP)) continue;
    if (skip_always && in_set(names[i], ALWAYS_CLEANUP)) continue;
    env_set(&seen, names[i], "1");
  }
  f = fopen(path, "w");
  if (!f) {
    env_free(&seen);
    return;
  }
  for (size_t i = 0; i < seen.len; i++) fprintf(f, "%s\n", seen.items[i].k);
  fclose(f);
  env_free(&seen);
}

static int get_systemd_env(sd_bus *bus, env_list *out) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *reply = NULL;
  int r = sd_bus_get_property(bus, SD_DEST, SD_PATH, SD_MGR, "Environment", &err, &reply, "as");
  if (r < 0) {
    fprintf(stderr, "omarchy-session-launch: get Environment failed: %s\n",
            err.message ? err.message : strerror(-r));
    sd_bus_error_free(&err);
    return r;
  }
  r = sd_bus_message_enter_container(reply, 'a', "s");
  if (r >= 0) {
    const char *s = NULL;
    while ((r = sd_bus_message_read(reply, "s", &s)) > 0) env_add_kv(out, s);
    sd_bus_message_exit_container(reply);
  }
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  return r < 0 ? r : 0;
}

static int push_env(sd_bus *bus, const env_list *items, bool dbus_only) {
  if (items->len == 0) return 0;
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *m = NULL;
  int r = 0;

  if (!dbus_only) {
    r = sd_bus_message_new_method_call(bus, &m, SD_DEST, SD_PATH, SD_MGR, "SetEnvironment");
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'a', "s");
    for (size_t i = 0; r >= 0 && i < items->len; i++) {
      char *kv = NULL;
      if (asprintf(&kv, "%s=%s", items->items[i].k, items->items[i].v) < 0) { r = -ENOMEM; break; }
      r = sd_bus_message_append(m, "s", kv);
      free(kv);
    }
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r >= 0) r = sd_bus_call(bus, m, 0, &err, NULL);
    sd_bus_message_unref(m);
    if (r < 0) {
      fprintf(stderr, "omarchy-session-launch: SetEnvironment failed: %s\n",
              err.message ? err.message : strerror(-r));
      sd_bus_error_free(&err);
      return r;
    }
  }

  m = NULL;
  r = sd_bus_message_new_method_call(bus, &m, DBUS_DEST, DBUS_PATH, DBUS_IFACE,
                                     "UpdateActivationEnvironment");
  if (r < 0) return r;
  r = sd_bus_message_open_container(m, 'a', "{ss}");
  for (size_t i = 0; r >= 0 && i < items->len; i++)
    r = sd_bus_message_append(m, "{ss}", items->items[i].k, items->items[i].v);
  if (r >= 0) r = sd_bus_message_close_container(m);
  if (r >= 0) r = sd_bus_call(bus, m, 0, &err, NULL);
  sd_bus_message_unref(m);
  if (r < 0) {
    fprintf(stderr, "omarchy-session-launch: UpdateActivationEnvironment failed: %s\n",
            err.message ? err.message : strerror(-r));
  }
  sd_bus_error_free(&err);
  return r;
}

static int unset_systemd_env(sd_bus *bus, char **names, size_t n) {
  if (n == 0) return 0;
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *m = NULL;
  int r = sd_bus_message_new_method_call(bus, &m, SD_DEST, SD_PATH, SD_MGR, "UnsetEnvironment");
  if (r < 0) return r;
  r = sd_bus_message_open_container(m, 'a', "s");
  for (size_t i = 0; r >= 0 && i < n; i++) r = sd_bus_message_append(m, "s", names[i]);
  if (r >= 0) r = sd_bus_message_close_container(m);
  if (r >= 0) r = sd_bus_call(bus, m, 0, &err, NULL);
  sd_bus_message_unref(m);
  sd_bus_error_free(&err);
  return r;
}

static bool has_all_vars(const env_list *e, char **vars, size_t n) {
  for (size_t i = 0; i < n; i++) {
    const char *v = env_get(e, vars[i]);
    if (!v || !v[0]) return false;
  }
  return true;
}

static int on_bus_signal(sd_bus_message *m, void *userdata, sd_bus_error *err) {
  (void)m; (void)err;
  *(int *)userdata = 1;
  return 0;
}

static int wait_for_vars(sd_bus *bus, char **vars, size_t n, int timeout_s, env_list *final_env) {
  int changed = 0;
  sd_bus_slot *slot = NULL;
  sd_bus_add_match(bus, &slot,
      "type='signal',sender='org.freedesktop.systemd1',path='/org/freedesktop/systemd1',"
      "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",
      on_bus_signal, &changed);

  struct timespec start, now;
  clock_gettime(CLOCK_MONOTONIC, &start);

  for (;;) {
    env_list cur = {0};
    if (get_systemd_env(bus, &cur) == 0 && has_all_vars(&cur, vars, n)) {
      if (final_env) *final_env = cur;
      else env_free(&cur);
      sd_bus_slot_unref(slot);
      return 0;
    }
    env_free(&cur);

    clock_gettime(CLOCK_MONOTONIC, &now);
    int elapsed_ms = (int)((now.tv_sec - start.tv_sec) * 1000 +
                           (now.tv_nsec - start.tv_nsec) / 1000000);
    if (elapsed_ms >= timeout_s * 1000) {
      sd_bus_slot_unref(slot);
      return -ETIMEDOUT;
    }
    /* Wait for PropertiesChanged signal, with 5ms fallback cap in case systemd skips signal */
    int wait_ms = 5;
    if (timeout_s * 1000 - elapsed_ms < wait_ms) wait_ms = timeout_s * 1000 - elapsed_ms;
    changed = 0;
    while (sd_bus_process(bus, NULL) > 0) {}
    if (!changed) sd_bus_wait(bus, (uint64_t)wait_ms * 1000ULL);
    while (sd_bus_process(bus, NULL) > 0) {}
  }
}

static void collect_wait_vars(char ***out, size_t *out_n, int extra_argc, char **extra_argv) {
  size_t cap = 16, n = 0;
  char **v = calloc(cap, sizeof(char *));
  v[n++] = strdup("WAYLAND_DISPLAY");
  const char *w = getenv("UWSM_WAIT_VARNAMES");
  if (w && w[0]) {
    char *copy = strdup(w);
    for (char *tok = strtok(copy, " \t"); tok; tok = strtok(NULL, " \t")) {
      if (valid_varname(tok)) {
        if (n == cap) { cap *= 2; v = realloc(v, cap * sizeof(char *)); }
        v[n++] = strdup(tok);
      }
    }
    free(copy);
  }
  for (int i = 0; i < extra_argc; i++) {
    if (valid_varname(extra_argv[i])) {
      if (n == cap) { cap *= 2; v = realloc(v, cap * sizeof(char *)); }
      v[n++] = strdup(extra_argv[i]);
    }
  }
  *out = v;
  *out_n = n;
}

static int cmd_prepare_env(void) {
  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) < 0) return 1;
  ensure_uwsm_dir();

  env_list env_pre = {0}, env_login = {0}, env_merged = {0}, env_post = {0}, set_env = {0};
  if (get_systemd_env(bus, &env_pre) < 0) return 1;

  char path[256];
  uwsm_path(path, sizeof(path), "env_pre");
  write_nul_env(path, &env_pre);

  uwsm_path(path, sizeof(path), "env_login");
  bool have_login = read_nul_env(path, &env_login, true);

  for (size_t i = 0; i < env_pre.len; i++) env_set(&env_merged, env_pre.items[i].k, env_pre.items[i].v);
  for (size_t i = 0; i < env_login.len; i++) env_set(&env_merged, env_login.items[i].k, env_login.items[i].v);

  uint8_t rnd[8];
  if (getrandom(rnd, sizeof(rnd), 0) != sizeof(rnd)) return 1;
  char mark[17];
  for (int i = 0; i < 8; i++) sprintf(mark + i * 2, "%02x", rnd[i]);
  mark[16] = '\0';

  char vars_file[256];
  snprintf(vars_file, sizeof(vars_file), "%s/uwsm/vars_%s", runtime_dir(), mark);
  FILE *vf = fopen(vars_file, "w");
  if (!vf) return 1;
  fprintf(vf,
      "__SELF_NAME__='uwsm'\n"
      "__WM_ID__='hyprland.desktop'\n"
      "__WM_ID_UNIT_STRING__='hyprland.desktop'\n"
      "__WM_BIN_ID__='start_hyprland'\n"
      "__WM_DESKTOP_NAMES__='Hyprland'\n"
      "__WM_FIRST_DESKTOP_NAME__='Hyprland'\n"
      "__WM_DESKTOP_NAMES_EXCLUSIVE__='true'\n"
      "__LOAD_PROFILE__='%s'\n"
      "__OIFS__=\" \t\n\"\n"
      "__RANDOM_MARK__=%s\n"
      "IN_UWSM_ENV_PRELOADER=true\n",
      have_login ? "false" : "true", mark);
  fclose(vf);

  int pfd[2];
  if (pipe(pfd) < 0) return 1;
  pid_t pid = fork();
  if (pid < 0) return 1;
  if (pid == 0) {
    close(pfd[0]);
    dup2(pfd[1], STDOUT_FILENO);
    close(pfd[1]);
    char **envp = calloc(env_merged.len + 1, sizeof(char *));
    for (size_t i = 0; i < env_merged.len; i++)
      asprintf(&envp[i], "%s=%s", env_merged.items[i].k, env_merged.items[i].v);
    char *argv[] = {
      "/bin/sh", "/usr/lib/uwsm/prepare-env.sh", vars_file,
      "/usr/share/uwsm/plugins/start_hyprland.sh", NULL
    };
    execve("/bin/sh", argv, envp);
    _exit(127);
  }
  close(pfd[1]);

  size_t cap = 65536, len = 0;
  char *buf = malloc(cap);
  ssize_t nr;
  while ((nr = read(pfd[0], buf + len, cap - len - 1)) > 0) {
    len += (size_t)nr;
    if (cap - len < 4096) { cap *= 2; buf = realloc(buf, cap); }
  }
  close(pfd[0]);
  buf[len] = '\0';

  int status = 0;
  waitpid(pid, &status, 0);
  unlink(vars_file);

  char *pos = memmem(buf, len, mark, 16);
  if (!pos || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    if (len > 0) fwrite(buf, 1, pos ? (size_t)(pos - buf) : len, stderr);
    fprintf(stderr, "omarchy-session-launch: prepare-env.sh failed (rc=%d, sentinel=%s)\n",
            WIFEXITED(status) ? WEXITSTATUS(status) : -1, pos ? "ok" : "missing");
    free(buf);
    return 1;
  }
  if (pos > buf) fwrite(buf, 1, (size_t)(pos - buf), stdout);

  size_t off = (size_t)(pos - buf) + 16;
  while (off < len) {
    if (buf[off]) env_add_kv(&env_post, buf + off);
    off += strlen(buf + off) + 1;
  }
  free(buf);

  for (size_t i = 0; i < env_post.len; i++) {
    const char *k = env_post.items[i].k, *v = env_post.items[i].v;
    if (in_set(k, NEVER_EXPORT) || in_set(k, ALWAYS_UNSET)) continue;
    const char *prev = env_get(&env_pre, k);
    if (!prev || strcmp(prev, v) != 0 || in_set(k, ALWAYS_EXPORT))
      env_set(&set_env, k, v);
  }

  char **unset_vars = calloc(env_pre.len + 1, sizeof(char *));
  size_t n_unset = 0;
  for (size_t i = 0; i < env_pre.len; i++) {
    const char *k = env_pre.items[i].k;
    if (!env_get(&env_post, k) || in_set(k, ALWAYS_UNSET)) unset_vars[n_unset++] = env_pre.items[i].k;
  }

  char **cleanup_vars = calloc(set_env.len + 1, sizeof(char *));
  for (size_t i = 0; i < set_env.len; i++) cleanup_vars[i] = set_env.items[i].k;
  uwsm_path(path, sizeof(path), "env_cleanup.list");
  append_cleanup_list(path, cleanup_vars, set_env.len, false);

  int rc = push_env(bus, &set_env, false) < 0 ? 1 : 0;
  if (rc == 0 && n_unset > 0) unset_systemd_env(bus, unset_vars, n_unset);

  free(unset_vars);
  free(cleanup_vars);
  env_free(&env_pre);
  env_free(&env_login);
  env_free(&env_merged);
  env_free(&env_post);
  env_free(&set_env);
  sd_bus_unref(bus);
  return rc;
}

static int cmd_exec(int argc, char **argv) {
  int idx = 0;
  if (idx < argc && strcmp(argv[idx], "--") == 0) idx++;
  if (idx >= argc) {
    fprintf(stderr, "omarchy-session-launch exec: missing command\n");
    return 1;
  }

  setenv("HYPRLAND_NO_SD_NOTIFY", "1", 1);

  env_list env_pre = {0};
  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) >= 0) {
    get_systemd_env(bus, &env_pre);
    sd_bus_unref(bus);
  }

  pid_t child = fork();
  if (child == 0) {
    if (fork() != 0) _exit(0);
    sd_bus *wbus = NULL;
    if (sd_bus_open_user(&wbus) < 0) _exit(1);
    char **wvars = NULL;
    size_t nw = 0;
    collect_wait_vars(&wvars, &nw, 0, NULL);
    env_list env_now = {0};
    if (wait_for_vars(wbus, wvars, nw, 30, &env_now) == 0) {
      env_list delta = {0};
      for (size_t i = 0; i < env_now.len; i++) {
        const char *k = env_now.items[i].k, *v = env_now.items[i].v;
        const char *prev = env_get(&env_pre, k);
        if (!prev || strcmp(prev, v) != 0) env_set(&delta, k, v);
      }
      if (delta.len > 0) {
        push_env(wbus, &delta, true);
        char **dnames = calloc(delta.len, sizeof(char *));
        for (size_t i = 0; i < delta.len; i++) dnames[i] = delta.items[i].k;
        char cpath[256];
        uwsm_path(cpath, sizeof(cpath), "env_cleanup.list");
        append_cleanup_list(cpath, dnames, delta.len, true);
        free(dnames);
      }
      env_free(&delta);
      env_free(&env_now);
      sd_notify(0, "READY=1\nNOTIFYACCESS=exec");
      sd_notify_barrier(0, 5 * 1000000ULL);
    }
    sd_bus_unref(wbus);
    _exit(0);
  } else if (child > 0) {
    waitpid(child, NULL, 0);
  }
  env_free(&env_pre);

  execvp(argv[idx], argv + idx);
  perror("omarchy-session-launch exec");
  return 127;
}

static int cmd_waitenv(int argc, char **argv) {
  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) < 0) return 1;
  char **wvars = NULL;
  size_t nw = 0;
  collect_wait_vars(&wvars, &nw, argc, argv);
  int r = wait_for_vars(bus, wvars, nw, 30, NULL);
  for (size_t i = 0; i < nw; i++) free(wvars[i]);
  free(wvars);
  sd_bus_unref(bus);
  return r == 0 ? 0 : 1;
}

static int get_unit_state(sd_bus *bus, const char *unit, char *out, size_t n) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *reply = NULL;
  const char *upath = NULL;
  int r = sd_bus_call_method(bus, SD_DEST, SD_PATH, SD_MGR, "GetUnit", &err, &reply, "s", unit);
  if (r < 0) {
    sd_bus_error_free(&err);
    snprintf(out, n, "inactive");
    return 0;
  }
  sd_bus_message_read(reply, "o", &upath);
  char *path_copy = upath ? strdup(upath) : NULL;
  sd_bus_message_unref(reply);
  if (!path_copy) { snprintf(out, n, "inactive"); return 0; }
  char *state = NULL;
  r = sd_bus_get_property_string(bus, SD_DEST, path_copy, "org.freedesktop.systemd1.Unit",
                                 "ActiveState", &err, &state);
  free(path_copy);
  sd_bus_error_free(&err);
  if (r < 0 || !state) { snprintf(out, n, "inactive"); return 0; }
  snprintf(out, n, "%s", state);
  free(state);
  return 0;
}

typedef struct {
  int *changed;
  char start_job[256];
  bool start_job_failed;
} job_watch;

static int on_job_removed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
  (void)err;
  job_watch *jw = userdata;
  *jw->changed = 1;
  uint32_t id = 0;
  const char *job = NULL, *unit = NULL, *result = NULL;
  if (sd_bus_message_read(m, "uoss", &id, &job, &unit, &result) >= 0 &&
      jw->start_job[0] && job && strcmp(job, jw->start_job) == 0) {
    jw->start_job[0] = '\0';
    if (!result || strcmp(result, "done") != 0) jw->start_job_failed = true;
  }
  return 0;
}

static int cmd_start(const char *desktop_id) {
  printf("Selected compositor ID: %s\n", desktop_id);
  fflush(stdout);

  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) < 0) return 1;
  ensure_uwsm_dir();

  env_list cur = {0};
  for (char **e = environ; *e; e++) env_add_kv(&cur, *e);
  char path[256];
  uwsm_path(path, sizeof(path), "env_login");
  write_nul_env(path, &cur);

  uwsm_path(path, sizeof(path), "env_session.conf");
  FILE *sf = fopen(path, "w");
  if (sf) {
    for (size_t i = 0; SESSION_SPECIFIC[i]; i++) {
      const char *v = getenv(SESSION_SPECIFIC[i]);
      if (v && v[0]) fprintf(sf, "%s=%s\n", SESSION_SPECIFIC[i], v);
    }
    fclose(sf);
  }
  env_free(&cur);

  sd_bus_error err = SD_BUS_ERROR_NULL;
  char bind_unit[128], target_unit[160];
  snprintf(bind_unit, sizeof(bind_unit), "wayland-session-bindpid@%d.service", (int)getpid());
  snprintf(target_unit, sizeof(target_unit), "wayland-session-envelope@%s.target", desktop_id);

  sd_bus_call_method(bus, SD_DEST, SD_PATH, SD_MGR, "Subscribe", &err, NULL, "");
  sd_bus_error_free(&err);

  sd_bus_call_method(bus, SD_DEST, SD_PATH, SD_MGR, "StartUnit", &err, NULL, "ss", bind_unit, "replace");
  sd_bus_error_free(&err);

  int changed = 0;
  job_watch jw = { .changed = &changed };
  sd_bus_slot *slot_props = NULL, *slot_job = NULL, *slot_removed = NULL;
  sd_bus_add_match(bus, &slot_props,
      "type='signal',sender='org.freedesktop.systemd1',interface='org.freedesktop.DBus.Properties',"
      "member='PropertiesChanged'", on_bus_signal, &changed);
  sd_bus_add_match(bus, &slot_job,
      "type='signal',sender='org.freedesktop.systemd1',interface='org.freedesktop.systemd1.Manager',"
      "member='JobRemoved'", on_job_removed, &jw);
  sd_bus_add_match(bus, &slot_removed,
      "type='signal',sender='org.freedesktop.systemd1',interface='org.freedesktop.systemd1.Manager',"
      "member='UnitRemoved'", on_bus_signal, &changed);

  sd_bus_message *reply = NULL;
  int r = sd_bus_call_method(bus, SD_DEST, SD_PATH, SD_MGR, "StartUnit", &err, &reply, "ss",
                             target_unit, "replace");
  if (r < 0) {
    fprintf(stderr, "omarchy-session-launch: StartUnit %s failed: %s\n",
            target_unit, err.message ? err.message : strerror(-r));
    sd_bus_error_free(&err);
    sd_bus_slot_unref(slot_props);
    sd_bus_slot_unref(slot_job);
    sd_bus_slot_unref(slot_removed);
    sd_bus_unref(bus);
    return 1;
  }
  const char *job_path = NULL;
  if (reply && sd_bus_message_read(reply, "o", &job_path) >= 0 && job_path) {
    snprintf(jw.start_job, sizeof(jw.start_job), "%s", job_path);
  }
  sd_bus_message_unref(reply);

  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGHUP);
  sigaddset(&mask, SIGINT);
  sigprocmask(SIG_BLOCK, &mask, NULL);
  int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

  bool stopping = false, seen_running = false, need_check = true;
  int rc = 0;
  for (;;) {
    while (sd_bus_process(bus, NULL) > 0) {}
    if (jw.start_job_failed) {
      rc = 1;
      break;
    }
    if (changed) {
      changed = 0;
      need_check = true;
    }
    if (need_check) {
      need_check = false;
      char state[32] = "";
      get_unit_state(bus, target_unit, state, sizeof(state));
      if (strcmp(state, "active") == 0 || strcmp(state, "activating") == 0) seen_running = true;
      else if (seen_running || stopping) {
        if (strcmp(state, "failed") == 0) rc = 1;
        break;
      }
    }

    int timeout_ms = -1;
    uint64_t bus_timeout = UINT64_MAX;
    if (sd_bus_get_timeout(bus, &bus_timeout) >= 0 && bus_timeout != UINT64_MAX) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      uint64_t now_us = (uint64_t)now.tv_sec * 1000000ULL + (uint64_t)(now.tv_nsec / 1000);
      if (bus_timeout <= now_us) timeout_ms = 0;
      else {
        uint64_t diff_ms = (bus_timeout - now_us + 999) / 1000;
        timeout_ms = diff_ms > INT_MAX ? INT_MAX : (int)diff_ms;
      }
    }

    struct pollfd pfds[2] = {
      { .fd = sd_bus_get_fd(bus), .events = (short)sd_bus_get_events(bus) },
      { .fd = sfd, .events = POLLIN }
    };
    int pr = poll(pfds, 2, timeout_ms);
    if (pr < 0 && errno == EINTR) continue;
    if (pr > 0 && (pfds[1].revents & POLLIN)) {
      struct signalfd_siginfo si;
      (void)read(sfd, &si, sizeof(si));
      if (!stopping) {
        stopping = true;
        need_check = true;
        sd_bus_call_method(bus, SD_DEST, SD_PATH, SD_MGR, "StopUnit", &err, NULL, "ss",
                           target_unit, "replace");
        sd_bus_error_free(&err);
      }
    }
  }

  close(sfd);
  sd_bus_slot_unref(slot_props);
  sd_bus_slot_unref(slot_job);
  sd_bus_slot_unref(slot_removed);
  sd_bus_unref(bus);
  return rc;
}

static int cmd_drop_master(int argc, char **argv) {
  for (int i = 0; i < argc; i++) {
    char *colon = strchr(argv[i], ':');
    if (!colon) continue;
    int fd = atoi(argv[i]);
    const char *dev = colon + 1;
    if (ioctl(fd, 0x641F, 0) == 0) {
      printf("%s had no DRM master, so its opening made one; dropped it\n", dev);
    } else if (errno != EINVAL) {
      fprintf(stderr, "cannot drop DRM master of %s: %s\n", dev, strerror(errno));
      return 1;
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: omarchy-session-launch <start [id]|prepare-env|exec -- cmd|waitenv|drop-master fd:dev...>\n");
    return 2;
  }
  if (strcmp(argv[1], "start") == 0) return cmd_start(argc > 2 ? argv[2] : "hyprland.desktop");
  if (strcmp(argv[1], "prepare-env") == 0) return cmd_prepare_env();
  if (strcmp(argv[1], "exec") == 0) return cmd_exec(argc - 2, argv + 2);
  if (strcmp(argv[1], "waitenv") == 0) return cmd_waitenv(argc - 2, argv + 2);
  if (strcmp(argv[1], "drop-master") == 0) return cmd_drop_master(argc - 2, argv + 2);
  fprintf(stderr, "Unknown subcommand: %s\n", argv[1]);
  return 2;
}

/*
 * The launcher update, on the simulated PS5 kernel of ps5_loader_launch_host.c: a released loader and core run Linux, the launcher is updated, and the current loader must start the current core.
 * The manager ends the old resident loader before it starts the current one (InnerOS-Launcher manager/src/session.c stop_loaders), so every update here starts with end_loader().
 * A scenario fails on a status other than 0, on a kernel the loader broke, on any text of a current loader step that refuses or asks for a reboot, and on a marker that asks for one
 * (markers are the loader's log: "reinit-refused" there is the old core being left alone for a new one).
 */
#define main launch_host_main
#define sceKernelSendNotificationRequest launch_host_notification
#include "ps5_loader_launch_host.c"
#undef sceKernelSendNotificationRequest
#undef main
#include <regex.h>
#include <sys/prctl.h>

extern const void *old_g_loader_fw_table;
extern __typeof__(kdset_dmap_1060) old_kdset_dmap_1060;
extern __typeof__(fw1060_profile_bind) old_fw1060_profile_bind;

static const uint8_t *old_golden;
static size_t old_golden_size;
static uint32_t new_abi;
static unsigned stride;

int old_loader_fw_table_open(uint32_t fw, uint32_t soc, uint8_t **table, size_t *size)
{
  (void)fw; (void)soc;
  *table = malloc(old_golden_size);
  memcpy(*table, old_golden, old_golden_size);
  *size = old_golden_size;
  old_g_loader_fw_table = *table;
  old_kdset_dmap_1060(DMAP);
  return old_fw1060_profile_bind(*table, TEXT, DATA);
}

/* What the user would read. */
int sceKernelSendNotificationRequest(int a, notify_request_t *request, size_t c, int d)
{
  (void)a; (void)c; (void)d;
  dprintf(2, "NOTIFICATION %.*s\n", (int)sizeof(request->message), request->message);
  return 0;
}

/* ---- output: a loader writes to the file of its side; the current side's is read for forbidden text ---- */
static FILE *old_log, *new_log;
#define REBOOT "reboot|restart (the |your )?(ps5|console)|power[ -]?(it )?(off|cycle)|turn (it |the ps5 |your ps5 )?off"
static regex_t reboot, refusal;
static void check_text(const char *what, const char *text, const regex_t *forbidden)
{
  if (!regexec(forbidden, text, 0, NULL, 0)) {
    printf("FAIL %s: refusal or reboot text: %s\n", what, text);
    exit(1);
  }
}
static int logged_step(FILE *log, int (*start)(void), unsigned kill_at)
{
  int out, err, status;
  fflush(NULL);
  out = dup(1); err = dup(2);
  dup2(fileno(log), 1); dup2(fileno(log), 2);
  quiet = 0;
  status = step(start, kill_at);      /* a broken kernel ends the process in here: main() shows the logs */
  fflush(NULL);
  dup2(out, 1); dup2(err, 2);
  close(out); close(err);
  return status;
}
static int old_step(unsigned kill_at) { return logged_step(old_log, old_loader_main, kill_at); }
static int new_step(const char *what, unsigned kill_at)
{
  static char line[4096];
  static long read_to;
  const int fresh = !resident;
  const int status = logged_step(new_log, loader_main, kill_at);
  for (unsigned i = 0; i < nmarks; ++i) check_text(what, marks[i], &reboot);
  fseek(new_log, read_to, SEEK_SET);
  while (fgets(line, sizeof(line), new_log)) {
    check_text(what, line, &reboot);
    check_text(what, line, &refusal);
  }
  read_to = ftell(new_log);
  fseek(new_log, 0, SEEK_END);
  /* A new loader that found the same core and only held or re-initialised it has no bootstrap page to keep and ends: the manager starts the next one, as it does here. */
  if (!status && fresh && (saw("reinit-hold-same-blob") || saw("reinit-soft-prepared"))) {
    int ended;
    alarm(30);          /* a loader that stays after all ends the scenario */
    assert(waitpid(resident, &ended, 0) == resident);
    alarm(0);
    if (!WIFEXITED(ended) || WEXITSTATUS(ended)) { printf("FAIL %s: the loader died, wait status %x\n", what, ended); exit(1); }
    proc_gone(resident);
    resident = 0;
  }
  return status;
}

/* ---- the released side ---- */
static void installed(void) { end_loader(); boot(); blob("old"); }
static void old_launch(const char *what) { expect(what, old_step(0), 0); }
/* Linux ran, then the app was closed (or crashed): its process is gone, its attachment and the running core stay. */
static void old_session_ran(const char *what) { old_launch(what); session_killed(); }
static void old_launch_fails(void)
{
  S->core_error = 1;
  if (old_step(0) == 0) { printf("FAIL the released launch was meant to fail\n"); exit(1); }
  S->core_error = 0;
}

/* ---- the update ---- */
static void update(void) { end_loader(); blob("new"); }
static void current_launch(const char *what)
{
  expect(what, new_step(what, 0), 0);
  ready_for_app(what);
  if (rd32(M().image_address + CORE_STYLE) != 1 || rd32(M().image_address + 8) != new_abi) {
    printf("FAIL %s: the released core is still the one that answers\n", what);
    exit(1);
  }
}
/* The update's launch, then an ordinary session and relaunch after it. */
static void launches(void)
{
  current_launch("the first launch after the update");
  session_killed();
  current_launch("the relaunch after it");
}

static void after_stop(void) { installed(); old_session_ran("released launch"); update(); launches(); }
/* The released loader's own end of a session: told so, it leaves on its own and touches nothing. */
static void after_clean_end(void)
{
  installed();
  old_session_ran("released launch");
  {
    const int fd = open(PHASE3_SESSION_PATH, O_WRONLY | O_TRUNC);
    assert(fd >= 0 && write(fd, "mode=end\n", 9) == 9);
    close(fd);
  }
  old_launch("the released loader ends");
  update();
  launches();
}
static void after_two(void) { installed(); old_session_ran("released launch"); old_session_ran("released relaunch"); update(); launches(); }
static void after_thread_inside(void)
{
  phase3_module_state_t m;
  installed();
  old_session_ran("released launch");
  m = M();
  m.inflight = 1;
  assert(!copy(G().state_address + MODULE_OFFSET, &m, sizeof(m), 1));
  update();
  launches();
}
static void after_core_stuck(void) { installed(); old_session_ran("released launch"); disks_open(); S->busy = STUCK; update(); launches(); }
static void after_failed_launch(void) { installed(); old_launch_fails(); update(); launches(); }
static void after_failed_relaunch(void) { installed(); old_session_ran("released launch"); old_launch_fails(); update(); launches(); }
static void current_fails_first(void)
{
  installed();
  old_session_ran("released launch");
  update();
  S->core_error = 1;
  if (new_step("the failing launch", 0) == 0) { printf("FAIL the current launch was meant to fail\n"); exit(1); }
  S->core_error = 0;
  launches();
}

/* A loader dies at every stride-th marker of `dies`; the launch after that works.  `before` leads up to it. */
static void released_dies(void (*before)(void))
{
  unsigned total;
  installed();
  before();
  old_launch("to count the markers");
  total = nmarks;
  for (unsigned at = 1; at < total; at += stride) {
    installed();
    before();
    if (old_step(at) != -1) continue;
    update();
    current_launch("after the released loader died");
  }
}
static void nothing(void) {}
static void one_session(void) { old_session_ran("released launch"); }
static void first_launch_dies(void) { released_dies(nothing); }
static void relaunch_dies(void) { released_dies(one_session); }
static void update_dies(void)
{
  unsigned total;
  installed();
  one_session();
  update();
  current_launch("to count the markers");
  total = nmarks;
  for (unsigned at = 1; at < total; at += stride) {
    installed();
    one_session();
    update();
    if (new_step("the launch that dies", at) == -1)
      current_launch("after the current loader died");
  }
}

static const struct { const char *name; void (*run)(void); } scenarios[] = {
  {"stopped cleanly", after_clean_end},
  {"crash, the app is gone", after_stop},
  {"crash after two sessions", after_two},
  {"crash, a thread stays in the core", after_thread_inside},
  {"crash, the core never stops", after_core_stuck},
  {"failed launch", after_failed_launch},
  {"failed relaunch", after_failed_relaunch},
  {"released loader dies, first launch", first_launch_dies},
  {"released loader dies, relaunch", relaunch_dies},
  {"current launch fails once", current_fails_first},
  {"current loader dies", update_dies},
};

static void tail(const char *title, FILE *log)
{
  char text[3000];
  size_t n;
  long size;
  fseek(log, 0, SEEK_END);
  size = ftell(log);
  fseek(log, size > (long)sizeof(text) - 1 ? size - (long)sizeof(text) + 1 : 0, SEEK_SET);
  n = fread(text, 1, sizeof(text) - 1, log);
  text[n] = 0;
  printf("---- %s\n%s\n", title, text);
}
static const uint8_t *table_file(const char *path, size_t *size)
{
  const int fd = open(path, O_RDONLY);
  const uint8_t *bytes;
  assert(fd >= 0);
  *size = (size_t)lseek(fd, 0, SEEK_END);
  bytes = mmap(NULL, *size, PROT_READ, MAP_PRIVATE, fd, 0);
  assert(bytes != MAP_FAILED);
  close(fd);
  return bytes;
}

int main(int argc, char **argv)
{
  unsigned failed = 0;
  signal(SIGPIPE, SIG_IGN);
  setvbuf(stdout, NULL, _IOLBF, 0);
  assert(argc == 5);
  golden = table_file(argv[1], &golden_size);
  old_golden = table_file(argv[2], &old_golden_size);
  new_abi = (uint32_t)atoi(argv[3]);
  stride = (unsigned)atoi(argv[4]);
  assert(stride);
  assert(!regcomp(&reboot, REBOOT, REG_EXTENDED | REG_ICASE | REG_NOSUB) && !regcomp(&refusal, "refus|won'?t touch", REG_EXTENDED | REG_ICASE | REG_NOSUB));
  S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  phys = mmap(NULL, PHYS_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  assert(S != MAP_FAILED && phys != MAP_FAILED);
  for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); ++i) {
    int st;
    pid_t child;
    old_log = tmpfile(); new_log = tmpfile();
    assert(old_log && new_log);
    child = fork();
    assert(child >= 0);
    if (!child) {
      setpgid(0, 0);
      scenarios[i].run();
      end_loader();
      _exit(0);
    }
    setpgid(child, child);
    assert(waitpid(child, &st, 0) == child);
    kill(-child, SIGKILL);              /* a failed scenario leaves its loader listening */
    const int ok = WIFEXITED(st) && !WEXITSTATUS(st);
    printf("%s  %s\n", ok ? "PASS" : "FAIL", scenarios[i].name);
    if (!ok) {
      ++failed;
      if (S->panic[0]) printf("kernel: %s\n", S->panic);
      tail("released loader", old_log);
      tail("current loader", new_log);
    }
    fclose(old_log); fclose(new_log);
  }
  return failed != 0;
}

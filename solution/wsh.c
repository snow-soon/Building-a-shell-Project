#include "wsh.h"
#include "dynamic_array.h"
#include "utils.h"
#include "hash_map.h"

#include <stdio.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdbool.h>

#include <sys/stat.h>
#include <unistd.h>

#define MAX_PIPE_SEG 128
#define MAX_ARGS     128

// === PATH empty일 때 중복 에러 억제용 플래그 ===
static int g_path_empty_flag = 0;

// ==== prototypes (add these near the top) ====
static int is_executable_path(const char *path);
static int count_leading_envpairs(char *const argv[]);

// history
static void history_add_raw(const char *line);
static void history_free_all(void);
static int  bi_history(int argc, char *const argv[]);

// builtins
static int bi_exit(int argc, char *const argv[]);
static int bi_cd(int argc, char *const argv[]);
static int bi_path(int argc, char *const argv[]);
static int bi_which(int argc, char *const argv[]);
static int bi_alias(int argc, char *const argv[]);
static int bi_unalias(int argc, char *const argv[]);
static int try_builtin(int argc, char *const argv[], int *handled);

// alias helpers
static int  cmp_alias_keys(const void *a, const void *b);
static void alias_print_sorted(const HashMap *hm);

// --- alias/builtin helpers (prototypes)
static void apply_alias_first_token(char ***argvp, int *argcp);

typedef enum {
  BI_NONE=0, BI_EXIT, BI_CD, BI_PATH, BI_WHICH, BI_ALIAS, BI_UNALIAS, BI_HISTORY
} BiKind;
static BiKind identify_builtin(const char *cmd);
static int run_builtin_in_child(int argc, char *const argv[]);

int rc;
HashMap *alias_hm = NULL;

static char **history_buf = NULL;
static size_t history_n = 0, history_cap = 0;

static int count_leading_envpairs(char *const argv[]) {
  int k = 0;
  for (; argv[k]; k++) {
    char *eq = strchr(argv[k], '=');
    if (!eq || eq == argv[k]) break; // '='가 없거나 이름이 비면 중단
  }
  return k;
}

static int is_executable_path(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return 0;
  if (!S_ISREG(st.st_mode)) return 0;       // 디렉토리/특수파일 제외
  return access(path, X_OK) == 0;
}

static void history_add_raw(const char *line) {
  if (!line) return;
  if (history_n + 1 > history_cap) {
    size_t nc = history_cap ? history_cap * 2 : 16;
    char **tmp = realloc(history_buf, nc * sizeof *tmp);
    if (!tmp) { perror("realloc"); return; }
    history_buf = tmp; history_cap = nc;
  }
  history_buf[history_n++] = strdup(line); // 그대로 저장(치환 전 원문)
}

static void history_free_all(void) {
  for (size_t i = 0; i < history_n; i++) free(history_buf[i]);
  free(history_buf); history_buf = NULL; history_n = history_cap = 0;
}

static int bi_which(int argc, char *const argv[]) {
  if (argc != 2) {
    wsh_warn("Incorrect usage of which. Correct format: which name\n");
    return EXIT_FAILURE;
  }
  const char *name = argv[1];

  // alias?
  char *ali = hm_get(alias_hm, name);
  if (ali) { printf("%s: aliased to '%s'\n", name, ali); fflush(stdout); return EXIT_SUCCESS; }

  // builtin?
  if (!strcmp(name, "exit") || !strcmp(name, "cd") || !strcmp(name, "path") ||
      !strcmp(name, "which") || !strcmp(name, "alias") || !strcmp(name, "unalias") ||
      !strcmp(name, "history")) {
    printf("%s: wsh builtin\n", name);
    fflush(stdout);
    return EXIT_SUCCESS;
  }

  // 절대/상대 경로?
  if (name[0]=='/' || name[0]=='.') {
    if (is_executable_path(name)) { printf("%s: found at %s\n", name, name); fflush(stdout); return EXIT_SUCCESS; }
    printf("%s: not found\n", name); fflush(stdout);
    return EXIT_FAILURE;
  }

  // PATH 검색
  char *path_env = getenv("PATH");
  if (!path_env || !*path_env) { wsh_warn("PATH empty or not set\n"); return EXIT_FAILURE; }

  char *paths = strdup(path_env); if (!paths) { perror("strdup"); return EXIT_FAILURE; }
  char *save = NULL;
  for (char *dir = strtok_r(paths, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
    size_t L = strlen(dir) + 1 + strlen(name) + 1;
    char *full = malloc(L);
    if (!full) { perror("malloc"); free(paths); return EXIT_FAILURE; }
    snprintf(full, L, "%s/%s", dir, name);
    if (is_executable_path(full)) {
      printf("%s: found at %s\n", name, full);
      fflush(stdout);
      free(full); free(paths); return EXIT_SUCCESS;
    }
    free(full);
  }
  free(paths);
  printf("%s: not found\n", name);
  fflush(stdout);
  return EXIT_FAILURE;
}

// qsort용 비교 함수(전역; 중첩 금지)
static int cmp_alias_keys(const void *a, const void *b) {
  const char *ka = *(const char * const *)a;
  const char *kb = *(const char * const *)b;
  return strcmp(ka, kb);
}

// 키 수집 → 정렬 출력 헬퍼
static void alias_print_sorted(const HashMap *hm) {
  // 1) 키/값 수집
  size_t cap = 16, n = 0;
  char **keys = malloc(cap * sizeof *keys);
  if (!keys) { perror("malloc"); return; }

  for (int b = 0; b < TABLE_SIZE; b++) {
    for (Entry *e = hm->buckets[b]; e; e = e->next) {
      if (n + 1 > cap) {
        cap *= 2;
        char **tmp = realloc(keys, cap * sizeof *tmp);
        if (!tmp) { perror("realloc"); goto OUT; }
        keys = tmp;
      }
      keys[n++] = strdup(e->key);
      if (!keys[n-1]) { perror("strdup"); n--; }
    }
  }

  // 2) 정렬
  qsort(keys, n, sizeof(char*), cmp_alias_keys);

  // 3) 출력
  for (size_t i = 0; i < n; i++) {
    char *val = hm_get((HashMap*)hm, keys[i]);
    if (val) { printf("%s = '%s'\n", keys[i], val); fflush(stdout); }
    free(keys[i]);
  }

OUT:
  free(keys);
}

// 이름이 유효한지 간단히 체크: 맨 앞은 [A-Za-z_], 이후는 [A-Za-z0-9_] 허용
static int is_valid_alias_name(const char *s) {
  if (!s || !*s) return 0;
  if (!( (s[0] >= 'A' && s[0] <= 'Z') ||
         (s[0] >= 'a' && s[0] <= 'z') ||
         s[0] == '_' )) return 0;
  for (const char *p = s+1; *p; ++p) {
    if (!(( *p >= 'A' && *p <= 'Z') ||
          ( *p >= 'a' && *p <= 'z') ||
          ( *p >= '0' && *p <= '9') ||
          *p == '_' )) return 0;
  }
  return 1;
}


static int bi_alias(int argc, char *const argv[]) {
  if (argc == 1) { alias_print_sorted(alias_hm); return EXIT_SUCCESS; }

  // 형식1: alias name = 'command'
  if (argc >= 4 && strcmp(argv[2], "=") == 0) {
    const char *name = argv[1];
    const char *to_store = argv[3];
    if (!is_valid_alias_name(name)) {
      wsh_warn("Incorrect usage of alias. Correct format: alias | alias name = 'command'\n");
      return EXIT_FAILURE;
    }
    hm_put(alias_hm, name, to_store);
    return EXIT_SUCCESS;
  }

  // 형식2: alias name='command'
  if (argc == 2) {
    char *eq = strchr(argv[1], '=');
    if (eq && eq != argv[1]) {
      *eq = '\0';
      const char *name = argv[1];
      const char *rhs  = eq + 1;
      if (!is_valid_alias_name(name)) {
        wsh_warn("Incorrect usage of alias. Correct format: alias | alias name = 'command'\n");
        return EXIT_FAILURE;
      }
      hm_put(alias_hm, name, rhs);
      return EXIT_SUCCESS;
    }
  }

  // 형식3: alias name 'command'  (등호 없이 공백 구분)
  if (argc == 3) {
    const char *name = argv[1];
    const char *to_store = argv[2];
    // *** 여기서 '=' 같은 잘못된 이름을 걸러냄 ***
    if (!is_valid_alias_name(name)) {
      wsh_warn("Incorrect usage of alias. Correct format: alias | alias name = 'command'\n");
      return EXIT_FAILURE;
    }
    hm_put(alias_hm, name, to_store); // 빈 문자열도 허용
    return EXIT_SUCCESS;
  }

  wsh_warn("Incorrect usage of alias. Correct format: alias | alias name = 'command'\n");
  return EXIT_FAILURE;
}


static int bi_unalias(int argc, char *const argv[]) {
  if (argc != 2) {
    wsh_warn("Incorrect usage of unalias. Correct format: unalias name\n");
    return EXIT_FAILURE;
  }
  hm_delete(alias_hm, argv[1]);  // 존재하지 않아도 에러 아님
  return EXIT_SUCCESS;
}

// ---- history builtin ---------------------------------------------------
static int parse_positive_int(const char *s, long *out) {
  if (!s || !*s) return 0;
  char *e; errno = 0; long v = strtol(s, &e, 10);
  if (errno || *e || v <= 0) return 0;
  *out = v; return 1;
}

static int bi_history(int argc, char *const argv[]) {
  if (argc == 1) {
    for (size_t i = 0; i < history_n; i++) { puts(history_buf[i]); }
    fflush(stdout);
    return EXIT_SUCCESS;
  }
  if (argc == 2) {
    long n;
    if (!parse_positive_int(argv[1], &n) || n < 1 || (size_t)n > history_n) {
      wsh_warn("Invalid argument passed to history\n");
      return EXIT_FAILURE;
    }
    puts(history_buf[n - 1]);
    fflush(stdout);
    return EXIT_SUCCESS;
  }
  wsh_warn("Incorrect usage of history. Correct format: history | history n\n");
  return EXIT_FAILURE;
}

// argv[0]가 alias면, alias를 더 이상 풀 게 없을 때까지 반복 확장한다.
// 무한 루프(순환 별칭) 방지를 위해 최대 10단계까지만 확장.
static void apply_alias_first_token(char ***argvp, int *argcp) {
    char **argv = *argvp;
    int argc = *argcp;
    if (argc <= 0) return;

    int depth = 0;
    while (depth < 10) {
        if (argc <= 0 || argv[0] == NULL) break;

        char *ali_cmd = hm_get(alias_hm, argv[0]);
        if (!ali_cmd) break; // 더 이상 alias 아님

        // alias 문자열 파싱
        char *ali_argv[128 + 1];
        int   ali_argc = 0;
        parseline_no_subst(ali_cmd, ali_argv, &ali_argc);

        // 별칭이 빈 명령인 경우(no-op): 전체 커맨드를 제거한다.
        if (ali_argc == 0) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            argv[0] = NULL;
            *argcp = 0;
            return;
        }

        // 병합: (ali_argv[0..] + 기존 argv[1..])
        char *merged[128 + 1];
        int m = 0;

        // alias 쪽 토큰 복사 (빈 토큰은 스킵)
        for (int i = 0; i < ali_argc && m < 128; i++) {
            if (ali_argv[i][0] == '\0') continue;
            merged[m++] = strdup(ali_argv[i]);
        }
        // 원래 커맨드의 나머지 인자 붙이기 (빈 토큰 스킵)
        for (int i = 1; i < argc && m < 128; i++) {
            if (argv[i][0] == '\0') continue;
            merged[m++] = strdup(argv[i]);
        }
        merged[m] = NULL;

        // 기존 argv 해제
        for (int i = 0; i < argc; i++) free(argv[i]);
        for (int i = 0; i < ali_argc; i++) free(ali_argv[i]);

        // 교체
        for (int i = 0; i < m; i++) argv[i] = merged[i];
        argv[m] = NULL;
        argc = m;

        // 다음 루프에서 새 argv[0]이 또 alias인지 확인
        depth++;
    }

    *argcp = argc;
    *argvp = argv;
}


static BiKind identify_builtin(const char *cmd) {
  if (!cmd) return BI_NONE;
  if (!strcmp(cmd, "exit"))    return BI_EXIT;
  if (!strcmp(cmd, "cd"))      return BI_CD;
  if (!strcmp(cmd, "path"))    return BI_PATH;
  if (!strcmp(cmd, "which"))   return BI_WHICH;
  if (!strcmp(cmd, "alias"))   return BI_ALIAS;
  if (!strcmp(cmd, "unalias")) return BI_UNALIAS;
  if (!strcmp(cmd, "history")) return BI_HISTORY;
  return BI_NONE;
}

// 파이프 자식에서 빌트인 실행 → 종료 코드 반환 (부모 상태는 안 바꿈)
static int run_builtin_in_child(int argc, char *const argv[]) {
  BiKind k = identify_builtin(argv[0]);
  switch (k) {
    case BI_EXIT:
      if (argc > 1) { wsh_warn("Incorrect usage of exit. Too many arguments\n"); return EXIT_FAILURE; }
      return EXIT_SUCCESS;
    case BI_CD:      return bi_cd(argc, argv);
    case BI_PATH:    return bi_path(argc, argv);
    case BI_WHICH:   return bi_which(argc, argv);
    case BI_ALIAS:   return bi_alias(argc, argv);
    case BI_UNALIAS: return bi_unalias(argc, argv);
    case BI_HISTORY: return bi_history(argc, argv);
    default:         return EXIT_FAILURE;
  }
}

static int try_builtin(int argc, char *const argv[], int *handled) {
  *handled = 0;
  if (argc == 0) return EXIT_SUCCESS;

  if (strcmp(argv[0], "exit")    == 0) { *handled = 1; return bi_exit(argc, argv); }
  if (strcmp(argv[0], "cd")      == 0) { *handled = 1; return bi_cd(argc, argv); }
  if (strcmp(argv[0], "path")    == 0) { *handled = 1; return bi_path(argc, argv); }

  if (strcmp(argv[0], "which")   == 0) { *handled = 1; return bi_which(argc, argv); }
  if (strcmp(argv[0], "alias")   == 0) { *handled = 1; return bi_alias(argc, argv); }
  if (strcmp(argv[0], "unalias") == 0) { *handled = 1; return bi_unalias(argc, argv); }
  if (strcmp(argv[0], "history") == 0) { *handled = 1; return bi_history(argc, argv); }

  return EXIT_SUCCESS;
}

/***************************************************
 * Helper Functions
 ***************************************************/
void wsh_free(void)
{
  if (alias_hm != NULL) { hm_free(alias_hm); alias_hm = NULL; }
  history_free_all();
}

void clean_exit(int return_code)
{
  wsh_free();
  exit(return_code);
}

void wsh_warn(const char *msg, ...)
{
  va_list args;
  va_start(args, msg);
  vfprintf(stderr, msg, args);
  va_end(args);
  rc = EXIT_FAILURE;
}

/***************************************************
 * Main
 ***************************************************/
int main(int argc, char **argv)
{
  alias_hm = hm_create();
  setenv("PATH", "/bin", 1);  // 과제 스펙 맞춤 초기 PATH

  if (argc > 2)
  {
    wsh_warn(INVALID_WSH_USE);
    return EXIT_FAILURE;
  }
  switch (argc)
  {
    case 1:
      interactive_main();
      break;
    case 2:
      rc = batch_main(argv[1]);
      break;
    default:
      break;
  }
  wsh_free();
  return rc;
}

/* cmd가 절대/상대 경로면 그대로, 아니면 PATH에서 찾아서 fullpath 반환. */
static bool resolve_executable(const char *cmd, char **out_fullpath) {
  *out_fullpath = NULL;

  if (cmd[0] == '/' || cmd[0] == '.') {
    if (access(cmd, X_OK) == 0) {
      *out_fullpath = strdup(cmd);
      return *out_fullpath != NULL;
    }
    return false;
  }

  char *path = getenv("PATH");
  if (!path || *path == '\0') {
    wsh_warn("PATH empty or not set\n");
    g_path_empty_flag = 1;
    return false;
  }
  g_path_empty_flag = 0;

  char *paths = strdup(path);
  if (!paths) { perror("strdup"); return false; }

  bool ok = false;
  char *save = NULL;
  for (char *dir = strtok_r(paths, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
    size_t L = strlen(dir) + 1 + strlen(cmd) + 1;
    char *full = malloc(L);
    if (!full) { perror("malloc"); free(paths); return false; }
    snprintf(full, L, "%s/%s", dir, cmd);
    if (access(full, X_OK) == 0) { *out_fullpath = full; ok = true; break; }
    free(full);
  }
  free(paths);
  return ok;
}

/* argv[0] 기준으로 실행. exec 실패/미발견 시 사양대로 에러 메시지 출력. */
static int exec_external_argv(char *const argv[]) {
  if (!argv || !argv[0]) return EXIT_SUCCESS;

  int env_k = count_leading_envpairs(argv);

  if (argv[env_k] == NULL) return EXIT_SUCCESS;

  char **exec_argv = (char**)argv + env_k;

  // ★ 가드: 커맨드가 빈 문자열이면 no-op
  if (exec_argv[0] && exec_argv[0][0] == '\0') {
    return EXIT_SUCCESS;
  }

  // 빈 alias (''로 매핑) 은 no-op 처리
  char *ali0 = hm_get(alias_hm, exec_argv[0]);
  if (ali0 && ali0[0] == '\0') {
    return EXIT_SUCCESS;
  }

  char *fullpath = NULL;
  if (!resolve_executable(exec_argv[0], &fullpath)) {
    if (!g_path_empty_flag) {
      wsh_warn(CMD_NOT_FOUND, exec_argv[0]);
    }
    return EXIT_FAILURE;
  }

  pid_t pid = fork();
  if (pid < 0) { perror("fork"); free(fullpath); return EXIT_FAILURE; }

  if (pid == 0) {
    for (int i = 0; i < env_k; i++) {
      char *eq = strchr(argv[i], '=');
      *eq = '\0';
      setenv(argv[i], eq + 1, 1);
      *eq = '='; // 원상복구
    }
    execv(fullpath, exec_argv);
    wsh_warn(CMD_NOT_FOUND, exec_argv[0]);
    _exit(127);
  }

  free(fullpath);

  int status = 0;
  if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return EXIT_FAILURE; }
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  return EXIT_FAILURE;
}

// --- Builtins: exit, cd, path ----------------------------------------------------
static int bi_exit(int argc, char *const argv[]) {
  (void)argv;
  if (argc > 1) { wsh_warn("Incorrect usage of exit. Too many arguments\n"); return EXIT_FAILURE; }
  clean_exit(rc);
  return EXIT_SUCCESS;
}

static int bi_cd(int argc, char *const argv[]) {
  if (argc > 2) { wsh_warn("Incorrect usage of cd. Correct format: cd | cd directory\n"); return EXIT_FAILURE; }
  const char *target = NULL;
  if (argc == 1) {
    target = getenv("HOME");
    if (!target || !*target) { wsh_warn("cd: HOME not set\n"); return EXIT_FAILURE; }
  } else {
    target = argv[1];
  }
  if (chdir(target) != 0) { perror("cd"); return EXIT_FAILURE; }
  return EXIT_SUCCESS;
}

static int bi_path(int argc, char *const argv[]) {
  if (argc == 1) {
    const char *p = getenv("PATH");
    puts(p ? p : "");
    fflush(stdout);
    return EXIT_SUCCESS;
  }
  if (argc == 2) {
    if (setenv("PATH", argv[1], 1) != 0) { perror("setenv"); return EXIT_FAILURE; }
    return EXIT_SUCCESS;
  }
  wsh_warn("Incorrect usage of path. Correct format: path dir1:dir2:...:dirN\n");
  return EXIT_FAILURE;
}

static void trim_inplace(char *s) {
  if (!s) return;
  size_t n = strlen(s);
  while (n && (s[n-1]==' '||s[n-1]=='\t'||s[n-1]=='\r'||s[n-1]=='\n')) s[--n] = '\0';
  size_t i = 0; while (s[i]==' '||s[i]=='\t') i++;
  if (i) memmove(s, s+i, strlen(s+i)+1);
}

static int pipeline_execute_multi(const char *line_raw) {
  int ret = EXIT_FAILURE;

  char *line = strdup(line_raw);
  if (!line) { perror("strdup"); return EXIT_FAILURE; }

  char *segments[MAX_PIPE_SEG];
  int segc = 0;

  char *p = line;
  while (segc < MAX_PIPE_SEG) {
    char *bar = strchr(p, '|');
    if (bar) *bar = '\0';
    segments[segc++] = p;
    if (!bar) break;
    p = bar + 1;
  }

  for (int i = 0; i < segc; i++) {
    trim_inplace(segments[i]);
    if (*segments[i] == '\0') {
      wsh_warn("Empty command segment in pipeline\n");
      free(line);
      return EXIT_FAILURE;
    }
  }

  char **argvv[MAX_PIPE_SEG] = {0};
  int    argcv[MAX_PIPE_SEG] = {0};

  for (int i = 0; i < segc; i++) {
    argvv[i] = calloc(MAX_ARGS + 1, sizeof(char*));
    if (!argvv[i]) { perror("calloc"); segc = i; goto CLEAN_PARSE; }
    parseline_no_subst(segments[i], argvv[i], &argcv[i]);
    if (argcv[i] == 0) {
      wsh_warn("Empty command segment in pipeline\n");
      goto CLEAN_PARSE;
    }
    apply_alias_first_token(&argvv[i], &argcv[i]);
    if (argcv[i] == 0) {
      wsh_warn("Empty command segment in pipeline\n");
      goto CLEAN_PARSE;
    }
  }

  free(line); line = NULL;

  int pipesN = segc - 1;
  int pipes[MAX_PIPE_SEG - 1][2];
  for (int i = 0; i < pipesN; i++) {
    if (pipe(pipes[i]) < 0) {
      perror("pipe");
      pipesN = i;
      goto CLEAN_PIPES_BEFORE_FORK;
    }
  }

  pid_t pids[MAX_PIPE_SEG] = {0};
  for (int i = 0; i < segc; i++) {
    pid_t c = fork();
    if (c < 0) { perror("fork"); goto AFTER_FORK; }
    if (c == 0) {
      if (i > 0) {
        if (dup2(pipes[i-1][0], STDIN_FILENO) < 0) { perror("dup2"); _exit(127); }
      }
      if (i < segc - 1) {
        if (dup2(pipes[i][1], STDOUT_FILENO) < 0) { perror("dup2"); _exit(127); }
      }
      for (int kfd = 0; kfd < pipesN; kfd++) {
        close(pipes[kfd][0]); close(pipes[kfd][1]);
      }

      int env_k = count_leading_envpairs(argvv[i]);
      if (argvv[i][env_k] == NULL) _exit(0);
      for (int t = 0; t < env_k; t++) {
        char *eq = strchr(argvv[i][t], '=');
        *eq = '\0';
        setenv(argvv[i][t], eq + 1, 1);
        *eq = '=';
      }
      char **new_argv = &argvv[i][env_k];
      int    new_argc =  argcv[i] - env_k;

      // ★ '='가 커맨드로 남았다면 no-op로 종료 (외부 명령 시도 방지)
      if (new_argv[0] && strcmp(new_argv[0], "=") == 0) {
        _exit(0);
      }

      // 빈 alias (''로 매핑) 은 no-op
      char *ali0 = hm_get(alias_hm, new_argv[0]);
      if (ali0 && ali0[0] == '\0') {
        _exit(0);
      }

      // ★ 추가: 커맨드 자체가 NULL이거나 ""이면 no-op
      if (!new_argv[0] || new_argv[0][0] == '\0') {
        _exit(0);
      }

      BiKind bi = identify_builtin(new_argv[0]);
      if (bi != BI_NONE) {
        int code = run_builtin_in_child(new_argc, new_argv);
        _exit(code == EXIT_SUCCESS ? 0 : 1);
      } else {
        char *fullpath = NULL;
        if (!resolve_executable(new_argv[0], &fullpath)) {
          if (!g_path_empty_flag) {
            fprintf(stderr, CMD_NOT_FOUND, new_argv[0]);
          }
          _exit(127);
        }
        execv(fullpath, new_argv);
        fprintf(stderr, CMD_NOT_FOUND, new_argv[0]);
        _exit(127);
      }
    }

    pids[i] = c;
  }

AFTER_FORK:
  for (int k = 0; k < pipesN; k++) { close(pipes[k][0]); close(pipes[k][1]); }

  for (int i = 0; i < segc; i++) {
    int st = 0;
    if (pids[i] > 0 && waitpid(pids[i], &st, 0) < 0) perror("waitpid");
    if (i == segc - 1 && WIFEXITED(st) && WEXITSTATUS(st) == 0) ret = EXIT_SUCCESS;
  }

CLEAN_PIPES_BEFORE_FORK:
  for (int i = 0; i < segc; i++) {
    if (argvv[i]) {
      for (int j = 0; j < argcv[i]; j++) free(argvv[i][j]);
      free(argvv[i]);
    }
  }
  if (line) free(line);
  return ret;

CLEAN_PARSE:
  if (line) free(line);
  for (int i = 0; i < segc; i++) {
    if (argvv[i]) {
      for (int j = 0; j < argcv[i]; j++) free(argvv[i][j]);
      free(argvv[i]);
    }
  }
  return EXIT_FAILURE;
}

/* 한 줄을 파싱해 빌트인 우선 처리 후 외부 명령 실행. */
static int run_one_line(const char *line_raw) {
  if (!line_raw || !*line_raw) return EXIT_SUCCESS;

  if (strchr(line_raw, '|')) {
    int pret = pipeline_execute_multi(line_raw);
    rc = pret;
    return pret;
  }

  char *argv_local[128 + 1];
  int argc_local = 0;
  parseline_no_subst(line_raw, argv_local, &argc_local);

  char **argv_ptr = argv_local;
  apply_alias_first_token(&argv_ptr, &argc_local);

  // ★ alias 확장 결과, 실행할 커맨드가 없으면 성공 취급
  if (argc_local == 0 || argv_ptr[0] == NULL || argv_ptr[0][0] == '\0') {
    for (int i = 0; i < argc_local; i++) free(argv_local[i]);
    rc = EXIT_SUCCESS;
    return EXIT_SUCCESS;
  }

  // ★ 여기! '='가 명령 토큰으로 남으면 no-op 처리해서 외부 실행으로 안 빠지게 함
  if (strcmp(argv_local[0], "=") == 0) {
    for (int i = 0; i < argc_local; i++) free(argv_local[i]);
    rc = EXIT_SUCCESS;
    return EXIT_SUCCESS;
  }

  int handled = 0;
  int bi_rc = try_builtin(argc_local, argv_local, &handled);
  if (handled) {
    for (int i = 0; i < argc_local; i++) free(argv_local[i]);
    rc = bi_rc;
    return bi_rc;
  }

  int ret = exec_external_argv(argv_local);

  for (int i = 0; i < argc_local; i++) free(argv_local[i]);

  rc = ret;
  return ret;
}

/***************************************************
 * Modes of Execution
 ***************************************************/
void interactive_main(void)
{
  char line[1024 + 1];
  while (1) {
    fputs("wsh> ", stdout);
    fflush(stdout);

    if (fgets(line, sizeof(line), stdin) == NULL) {
      if (ferror(stdin)) {
        wsh_warn("fgets error\n");
      }
      break;
    }

    size_t n = strlen(line);
    while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = '\0';
    if (line[0] == '\0') continue;

    // 실행 후 history 기록 (자기 자신 출력 방지)
    history_add_raw(line);
    rc = run_one_line(line);
  }
}

int batch_main(const char *script_file)
{
  FILE *in = fopen(script_file, "r");
  if (!in) {
    perror("fopen");
    return EXIT_FAILURE;
  }

  char line[1024 + 1];
  while (fgets(line, sizeof(line), in) != NULL) {
    size_t n = strlen(line);
    while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = '\0';
    if (line[0] == '\0') continue;

    history_add_raw(line);
    int ret = run_one_line(line);

    if (ret != EXIT_SUCCESS) rc = EXIT_FAILURE;
  }

  fclose(in);
  return rc;
}

/***************************************************
 * Parsing
 ***************************************************/
void parseline_no_subst(const char *cmdline, char **argv, int *argc)
{
  if (!cmdline)
  {
    *argc = 0;
    argv[0] = NULL;
    return;
  }
  char *buf = strdup(cmdline);
  if (!buf)
  {
    perror("strdup");
    clean_exit(EXIT_FAILURE);
  }
  const size_t len = strlen(buf);
  if (len > 0 && buf[len - 1] == '\n')
    buf[len - 1] = ' ';
  else
  {
    char *new_buf = realloc(buf, len + 2);
    if (!new_buf)
    {
      perror("realloc");
      free(buf);
      clean_exit(EXIT_FAILURE);
    }
    buf = new_buf;
    strcat(buf, " ");
  }

  int count = 0;
  char *p = buf;
  while (*p && *p == ' ')
    p++;

  while (*p)
  {
    char *token_start = p;
    char *token = NULL;
    if (*p == '\'')
    {
      token_start = ++p;
      token = strchr(p, '\'');
      if (!token)
      {
        wsh_warn(MISSING_CLOSING_QUOTE);
        free(buf);
        for (int i = 0; i < count; i++) free(argv[i]);
        *argc = 0;
        argv[0] = NULL;
        return;
      }
      *token = '\0';
      p = token + 1;
    }
    else
    {
      token = strchr(p, ' ');
      if (!token)
        break;
      *token = '\0';
      p = token + 1;
    }
    argv[count] = strdup(token_start);
    if (!argv[count]) {
      perror("strdup");
      for (int i = 0; i < count; i++) free(argv[i]);
      free(buf);
      clean_exit(EXIT_FAILURE);
    }
    count++;
    while (*p && (*p == ' '))
      p++;
  }
  argv[count] = NULL;
  *argc = count;
  free(buf);
}

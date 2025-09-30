
/***************************************************
 * Headers
 *
 * 표준 라이브러리 → 시스템 헤더 → 프로젝트 헤더 순.
 * 외부 의존: POSIX (fork/exec/dup2/pipe/waitpid/access/chdir/getline)
 ***************************************************/
#include <ctype.h>
#include <errno.h>    // perror(), errno
#include <stdarg.h>   // va_list for wsh_warn()
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h> // waitpid()
#include <unistd.h>   // fork(), execv(), pipe(), dup2(), chdir(), access()

#include "wsh.h"
#include "dynamic_array.h"
#include "hash_map.h"
#include "utils.h"

/***************************************************
 * Globals
 *
 * rc: 마지막 명령 결과를 wsh 전체 상태로 반영.
 * alias_hm: alias 이름→치환 문자열 매핑.
 * history_da: 입력 라인(개행 제거) 히스토리 저장.
 *
 * 소유권:
 *  - alias_hm/history_da 컨테이너는 이 모듈에서 생성/파괴 책임.
 *  - history_da 안의 각 문자열은 heap 소유. wsh_free()에서 해제.
 ***************************************************/
int rc;
HashMap *alias_hm = NULL;
static DynamicArray *history_da = NULL;

/***************************************************
 * Forward Declarations
 *  - 구현 순서와 호출 순서를 분리해 가독성 향상.
 ***************************************************/
static int is_path_like(const char *cmd);
static char *find_in_path(const char *name);
static int resolve_command(char **argv, char **out_path, int *is_builtin);
static int exec_external(char **argv);

static int split_pipeline(const char *line, char ***segs_out, int *cnt_out);
static void free_segments(char **segs, int cnt);
static int precheck_pipeline_commands(char **segs, int cnt);
static int exec_pipeline(char **segs, int cnt);

static void expand_alias_first_token(char ***argvp, int *argcp);
static char **argv_prepend_tokens(char **dst_argv, int *dst_argc,
                                  char **prefix_argv, int prefix_argc);

static int run_line(const char *line_raw);
static int run_builtin(int argc, char **argv);
static int is_builtin_name(const char *s);

static char *normalize_path_arg(const char *arg);

/***************************************************
 * Small utils
 *
 * 예외 안전(not throwing) 관점에서 실패 시 즉시 종료/프로세스 종료.
 * 호출부는 반환값이 NULL이 아님을 가정 가능.
 ***************************************************/
static char *xstrdup(const char *s) {
  char *p = strdup(s ? s : "");
  if (!p) {
    perror("strdup");     // 환경에 따라 ENOMEM
    exit(EXIT_FAILURE);
  }
  return p;
}

static void *xmalloc(size_t n) {
  void *p = malloc(n);
  if (!p) {
    perror("malloc");
    exit(EXIT_FAILURE);
  }
  return p;
}

/* 공백만 포함하는지 검사.
 * 반환: 1(비어있음/공백만), 0(비공백 발견) */
static int is_blank_or_spaces(const char *s) {
  if (!s) return 1;
  for (; *s; s++)
    if (!isspace((unsigned char)*s)) return 0;
  return 1;
}

/***************************************************
 * Lifetime / Errors
 ***************************************************/
/* 전역 리소스 해제.
 * 다중 호출 안전(내부 포인터 NULL 처리) */
void wsh_free(void) {
  // alias hashmap
  if (alias_hm) {
    hm_free(alias_hm);    // hash_map.h가 키/값 소유권을 어떻게 처리하는지 주의
    alias_hm = NULL;
  }

  // history dynamic array: 원소 문자열들 -> data 버퍼 -> 구조체
  if (history_da) {
    for (size_t i = 0; i < history_da->size; i++) {
      free(history_da->data[i]);   // 각 항목은 strdup 등으로 heap 소유
    }
    free(history_da->data);
    free(history_da);
    history_da = NULL;
  }
}

/* 정리 후 종료. exit code는 호출자가 결정. */
void clean_exit(int return_code) {
  wsh_free();
  exit(return_code);
}

/* 포맷 가능한 경고 출력 + rc를 실패로 세팅.
 * 사용처: 사양상 “stderr로 특정 메시지 출력”해야 하는 경로. */
void wsh_warn(const char *msg, ...) {
  va_list args;
  va_start(args, msg);
  vfprintf(stderr, msg, args);
  va_end(args);
  rc = EXIT_FAILURE;
}

/***************************************************
 * PATH argument normalization
 *
 * 목적: PATH 빌트인에서 argv[1]이 따옴표로 둘러싸여 들어온 경우
 *       양끝 따옴표(' 또는 ") 제거 후 새 문자열 반환.
 * 소유권: 반환 포인터는 호출자 해제 필요.
 * 실패 시 NULL 반환 + perror 출력.
 ***************************************************/
static char *normalize_path_arg(const char *arg) {
  if (!arg) return NULL;

  size_t n = strlen(arg);
  if (n >= 2) {
    char c0 = arg[0], c1 = arg[n - 1];
    if ((c0 == '\'' && c1 == '\'') || (c0 == '\"' && c1 == '\"')) {
      char *t = (char *)malloc(n - 1);
      if (!t) { perror("malloc"); return NULL; }
      memcpy(t, arg + 1, n - 2);
      t[n - 2] = '\0';
      return t;
    }
  }

  // 감싸진 게 아니면 그대로 복사
  char *t = (char *)malloc(n + 1);
  if (!t) { perror("malloc"); return NULL; }
  memcpy(t, arg, n + 1);
  return t;
}

/***************************************************
 * PATH search & exec helpers
 ***************************************************/
/* 절대/상대 경로 여부.
 * 규칙: 시작 문자가 '/' 또는 '.' 이면 경로로 간주. */
static int is_path_like(const char *cmd) {
  return cmd && (cmd[0] == '/' || cmd[0] == '.'); // absolute or relative
}

/* PATH 환경변수에서 name을 탐색해 실행가능한 전체 경로 반환.
 * 반환: heap 문자열(호출자 free) 또는 NULL(PATH 비어 있거나 미발견).
 * 보안/주의: PATH 조작에 따라 예기치 못한 바이너리 실행 가능 → 신뢰 경로만 허용하는 상위 정책 필요. */
static char *find_in_path(const char *name) {
  // If PATH empty → error per spec
  const char *path = getenv("PATH");
  if (!path || strlen(path) == 0) {
    return NULL;
  }

  // Iterate colon-separated
  char *copy = xstrdup(path);
  char *save = NULL;

  for (char *dir = strtok_r(copy, ":", &save); dir;
       dir = strtok_r(NULL, ":", &save)) {
    size_t need = strlen(dir) + 1 + strlen(name) + 1;
    char *full = (char *)xmalloc(need);
    snprintf(full, need, "%s/%s", dir, name);
    if (access(full, X_OK) == 0) {  // 실행 가능?
      free(copy);
      return full;                  // 소유권 이전
    }
    free(full);
  }

  free(copy);
  return NULL;
}

/* argv[0]을 빌트인/경로/NAME on PATH로 해석.
 * out:
 *  - is_builtin: 1이면 빌트인(경로 탐색 불필요)
 *  - out_path: 외부 명령인 경우 실행 경로(호출자 free)
 * ret: 0(성공), -1(실패; 경고 출력 포함)
 * 사양 의존: PATH 비었을 때의 에러 메시지/코드는 문제 명세 준수. */
static int resolve_command(char **argv, char **out_path, int *is_builtin) {
  *is_builtin = 0;
  *out_path = NULL;

  if (!argv || !argv[0] || strlen(argv[0]) == 0) {
    wsh_warn(CMD_NOT_FOUND, "");
    return -1;
  }

  if (is_builtin_name(argv[0])) {
    *is_builtin = 1;
    return 0;
  }

  if (is_path_like(argv[0])) {
    if (access(argv[0], X_OK) == 0) {
      *out_path = xstrdup(argv[0]);
      return 0;
    } else {
      wsh_warn(CMD_NOT_FOUND, argv[0]);
      return -1;
    }
  }

  const char *p = getenv("PATH");
  if (!p || strlen(p) == 0) {
    wsh_warn(EMPTY_PATH);
    return -1;
  }

  char *full = find_in_path(argv[0]);
  if (!full) {
    wsh_warn(CMD_NOT_FOUND, argv[0]);
    return -1;
  }

  *out_path = full;
  return 0;
}

/***************************************************
 * Builtins
 *
 * 주의: 빌트인은 부모 프로세스 컨텍스트에서 실행되어야
 *       환경/상태(PATH, cwd, history 등)에 영향이 반영됨.
 ***************************************************/
static int bi_exit(int argc, char **argv) {
  if (argc > 1) {
    wsh_warn(INVALID_EXIT_USE);
    return EXIT_FAILURE;
  }
  (void)argv; // 미사용 매개변수 경고 제거
  clean_exit(rc);       // 마지막 rc로 종료(과제 스펙)
  return EXIT_SUCCESS;  // 도달 불가
}

/* `path`:
 *  - 인자 없음: 현재 PATH 출력(개행 포함)
 *  - 인자 1개: PATH를 해당 값으로 대체(setenv overwrite=1)
 *    - 따옴표로 감싼 인자 허용(normalize_path_arg)  */
static int bi_path(int argc, char **argv) {
  if (argc > 2) {
    wsh_warn(INVALID_PATH_USE);
    return EXIT_FAILURE;
  }

  if (argc == 1) {
    const char *p = getenv("PATH");
    printf("%s\n", p ? p : "");
    return EXIT_SUCCESS;
  }

  char *clean = normalize_path_arg(argv[1]); // 새로 할당됨
  if (!clean) {
    perror("malloc");
    return EXIT_FAILURE;
  }

  if (setenv("PATH", clean, 1) != 0) {
    perror("setenv");
    free(clean);
    return EXIT_FAILURE;
  }
  free(clean);
  return EXIT_SUCCESS;
}

/* `cd`:
 *  - 인자 없음: HOME으로 이동(없으면 에러 메시지)
 *  - 인자 1개: 해당 경로로 chdir()
 *  - 그 외: 사용법 에러 */
static int bi_cd(int argc, char **argv) {
  if (argc > 2) {
    wsh_warn(INVALID_CD_USE);
    return EXIT_FAILURE;
  }

  const char *target = NULL;
  if (argc == 1) {
    target = getenv("HOME");
    if (!target) {
      wsh_warn(CD_NO_HOME);
      return EXIT_FAILURE;
    }
  } else {
    target = argv[1];
  }

  if (chdir(target) != 0) {
    perror("cd");  // 구체적 실패 이유 표시(ENOENT, EACCES 등)
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}

/* `alias`:
 *  - 인자 없음: 사전순으로 전체 alias 출력
 *  - `alias name =`      : 빈 명령으로 등록
 *  - `alias name = 'cmd'`: 공백 포함 커맨드(토큰 1개로 들어옴)
 * 제약: name 공백/빈 문자열 불가 */
static int bi_alias(int argc, char **argv) {
  if (argc == 1) {
    hm_print_sorted(alias_hm);
    return EXIT_SUCCESS;
  }

  // 허용 형태:
  //   alias <name> =           (빈 명령)
  //   alias <name> = '<cmd>'   (공백 포함 시 단일 토큰으로 옴)
  if (argc == 3 && strcmp(argv[2], "=") == 0) {
    const char *name = argv[1];
    if (!name || name[0] == '\0') {
      wsh_warn(INVALID_ALIAS_USE);
      return EXIT_FAILURE;
    }
    hm_put(alias_hm, name, ""); // 빈 명령 허용
    return EXIT_SUCCESS;
  }

  if (argc == 4 && strcmp(argv[2], "=") == 0) {
    const char *name = argv[1];
    if (!name || name[0] == '\0') {
      wsh_warn(INVALID_ALIAS_USE);
      return EXIT_FAILURE;
    }
    hm_put(alias_hm, name, argv[3]);
    return EXIT_SUCCESS;
  }

  wsh_warn(INVALID_ALIAS_USE);
  return EXIT_FAILURE;
}

/* `unalias name`:
 *  - 미존재 키 삭제 시에도 에러 아님(관용적 동작) */
static int bi_unalias(int argc, char **argv) {
  if (argc != 2) {
    wsh_warn(INVALID_UNALIAS_USE);
    return EXIT_FAILURE;
  }
  hm_delete(alias_hm, argv[1]); // no error if not present
  return EXIT_SUCCESS;
}

/* 빌트인 이름 판정: which/resolve 전 단계에서 사용. */
static int is_builtin_name(const char *s) {
  return s && (strcmp(s, "exit") == 0 || strcmp(s, "alias") == 0 ||
               strcmp(s, "unalias") == 0 || strcmp(s, "which") == 0 ||
               strcmp(s, "path") == 0 || strcmp(s, "cd") == 0 ||
               strcmp(s, "history") == 0);
}

/* `which name`:
 *  - alias 우선 → 출력 포맷 WHICH_ALIAS
 *  - builtin     → WHICH_BUILTIN
 *  - 실행파일    → 경로 탐색(PATH 비었으면 경고), 없으면 WHICH_NOT_FOUND
 * 반환코드: 발견 시 0, 실패 시 1(스펙 추정) */
static int bi_which(int argc, char **argv) {
  if (argc != 2) {
    wsh_warn(INVALID_WHICH_USE);
    return EXIT_FAILURE;
  }

  const char *name = argv[1];

  // alias?
  char *av = hm_get(alias_hm, name);
  if (av) {
    printf(WHICH_ALIAS, name, av);
    return EXIT_SUCCESS;
  }

  // builtin?
  if (is_builtin_name(name)) {
    printf(WHICH_BUILTIN, name);
    return EXIT_SUCCESS;
  }

  // external
  if (is_path_like(name)) {
    if (access(name, X_OK) == 0) {
      printf(WHICH_EXTERNAL, name, name);
      return EXIT_SUCCESS;
    } else {
      printf(WHICH_NOT_FOUND, name);
      return EXIT_FAILURE;
    }
  } else {
    const char *path = getenv("PATH");
    if (!path || strlen(path) == 0) {
      wsh_warn(EMPTY_PATH);
      return EXIT_FAILURE;
    }
    char *full = find_in_path(name);
    if (full) {
      printf(WHICH_EXTERNAL, name, full);
      free(full);
      return EXIT_SUCCESS;
    }
    printf(WHICH_NOT_FOUND, name);
    return EXIT_FAILURE;
  }
}

/* `history`:
 *  - 인자 없음: 모든 항목(라인 그대로) 출력
 *  - `history n`: 1-based 인덱스, 범위/형식 검증 실패 시 HISTORY_INVALID_ARG
 * 성능: O(1) 접근(동적배열). */
static int bi_history(int argc, char **argv) {
  // 전체 목록
  if (argc == 1) {
    if (!history_da) return EXIT_SUCCESS;
    for (size_t i = 0; i < history_da->size; i++) {
      const char *s = da_get(history_da, i);
      if (!s) continue;
      fprintf(stdout, "%s\n", s); // 정확히 한 줄 + '\n'
    }
    return EXIT_SUCCESS;
  }

  // history n (1-based index)
  if (argc == 2) {
    char *end = NULL;
    long n = strtol(argv[1], &end, 10);
    if (!argv[1][0] || *end != '\0' || n < 1 || !history_da ||
        (size_t)n > history_da->size) {
      wsh_warn(HISTORY_INVALID_ARG);
      return EXIT_FAILURE;
    }
    const char *s = da_get(history_da, (size_t)n - 1);
    if (s) fprintf(stdout, "%s\n", s);
    return EXIT_SUCCESS;
  }

  // 그 외는 사용법 오류
  wsh_warn(INVALID_HISTORY_USE);
  return EXIT_FAILURE;
}

/* 빌트인 디스패치.
 * 주: 빌트인이 아니면 -1 반환 → 호출자가 외부 실행 경로로. */
static int run_builtin(int argc, char **argv) {
  if (argc == 0) return EXIT_SUCCESS;
  if (strcmp(argv[0], "exit")    == 0) return bi_exit(argc, argv);
  if (strcmp(argv[0], "path")    == 0) return bi_path(argc, argv);
  if (strcmp(argv[0], "cd")      == 0) return bi_cd(argc, argv);
  if (strcmp(argv[0], "alias")   == 0) return bi_alias(argc, argv);
  if (strcmp(argv[0], "unalias") == 0) return bi_unalias(argc, argv);
  if (strcmp(argv[0], "which")   == 0) return bi_which(argc, argv);
  if (strcmp(argv[0], "history") == 0) return bi_history(argc, argv);
  return -1; // not a builtin
}

/***************************************************
 * Alias expansion (first token only)
 *
 * 정책: argv[0]만 alias로 치환.
 *  - 값이 빈 문자열이면 최초 토큰 drop.
 *  - 값이 여러 토큰이면 선두에 접붙임(prefix) 후 원래 argv[0] 제거.
 * 주의: 재귀 확장은 하지 않음(무한 루프 위험 회피).
 ***************************************************/
static char **argv_prepend_tokens(char **dst_argv, int *dst_argc,
                                  char **prefix_argv, int prefix_argc) {
  // build: new = prefix_argv + dst_argv[1..]
  int  newc = prefix_argc + (*dst_argc - 1);
  char **newv = (char **)xmalloc((newc + 1) * sizeof(char *));

  int k = 0;
  for (int i = 0; i < prefix_argc; i++) newv[k++] = xstrdup(prefix_argv[i]);
  for (int i = 1; i < *dst_argc;  i++) newv[k++] = xstrdup(dst_argv[i]);
  newv[k] = NULL;

  // free old dst_argv(깊은 복사 했으므로 안전)
  for (int i = 0; i < *dst_argc; i++) free(dst_argv[i]);
  free(dst_argv);

  *dst_argc = newc;
  return newv;
}

static void expand_alias_first_token(char ***argvp, int *argcp) {
  if (*argcp == 0) return;

  char **argv = *argvp;
  char *ali = hm_get(alias_hm, argv[0]);
  if (!ali) return;

  // parse alias value into tokens
  char **av = (char **)xmalloc((MAX_ARGS + 1) * sizeof(char *));
  int ac = 0;
  parseline_no_subst(ali, av, &ac); // alias value may contain spaces/quotes

  if (ac == 0) {
    // alias to empty => drop the first token
    char **newv = (char **)xmalloc((*argcp) * sizeof(char *));
    int k = 0;
    for (int i = 1; i < *argcp; i++) newv[k++] = xstrdup(argv[i]);
    newv[k] = NULL;

    for (int i = 0; i < *argcp; i++) free(argv[i]);
    free(argv);

    *argvp = newv;
    *argcp = k;
  } else {
    *argvp = argv_prepend_tokens(argv, argcp, av, ac);
  }

  // free temp av tokens
  for (int i = 0; i < ac; i++) free(av[i]);
  free(av);
}

/***************************************************
 * Exec of a single command (no pipeline)
 *
 * 계약:
 *  - 빌트인이면 여기 오기 전 run_builtin()으로 처리해야 정상.
 *  - 외부 명령이면 fork/execv로 실행, 부모는 종료 코드 취합.
 * 신뢰성:
 *  - 자식에서 exec 실패 시 perror 출력 후 _exit(1).
 ***************************************************/
static int exec_external(char **argv) {
  // resolve path
  char *path = NULL;
  int is_bi = 0;

  if (resolve_command(argv, &path, &is_bi) != 0) {
    // error already printed (or to be printed below)
    return EXIT_FAILURE;
  }

  if (is_bi) {
    // shouldn't reach here; caller should run builtins in-process
    return run_builtin(0, NULL);
  }

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    return EXIT_FAILURE;
  }

  if (pid == 0) {
    // child
    execv(path, argv);
    // if returns -> error
    perror("execv");
    _exit(1);
  }

  free(path);

  int status = 0;
  if (waitpid(pid, &status, 0) < 0) {
    perror("waitpid");
    return EXIT_FAILURE;
  }

  if (WIFEXITED(status)) {
    int code = WEXITSTATUS(status);
    return (code == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
  }

  return EXIT_FAILURE; // 시그널 등 비정상 종료
}

/***************************************************
 * Pipelines
 *
 * 파이프라인 수용: 최대 128 세그먼트(문자열 기준) → 127 파이프.
 * 인용부호 처리: ' 단일 인용부호만 고려(사양 준수 가정).
 ***************************************************/
/* '|' 기준 분할(따옴표 내부의 '|'는 무시). 앞뒤 공백 트림.
 * out: segs_out(각 세그먼트 heap), cnt_out(개수)
 * 소유권: 호출자 free_segments() 필요. */
static int split_pipeline(const char *line, char ***segs_out, int *cnt_out) {
  // '|' 기준 최대 128 세그먼트로 분할, 앞뒤 공백 트림
  char *buf  = xstrdup(line);
  char **segs = (char **)xmalloc(sizeof(char *) * 129);
  int   cnt  = 0;

  char *p = buf;
  while (*p && cnt < 128) {
    // 선행 공백 전부 건너뛰기
    while (*p && isspace((unsigned char)*p)) p++;

    char *start = p;
    int in_quote = 0;

    while (*p) {
      if (*p == '\'') in_quote = !in_quote;
      if (!in_quote && *p == '|') break;
      p++;
    }

    // 세그먼트 [start, p)에서 후행 공백 제거
    char *end = p;
    while (end > start && isspace((unsigned char)*(end - 1))) end--;

    size_t len = (size_t)(end - start);
    char *seg = (char *)xmalloc(len + 1);
    memcpy(seg, start, len);
    seg[len] = '\0';

    segs[cnt++] = seg;

    if (*p == '|') p++; // '|' 스킵 후 다음 세그먼트
  }

  free(buf);
  segs[cnt] = NULL;
  *segs_out = segs;
  *cnt_out  = cnt;
  return 0;
}

/* split_pipeline으로 생성된 세그먼트 해제. */
static void free_segments(char **segs, int cnt) {
  for (int i = 0; i < cnt; i++) free(segs[i]);
  free(segs);
}

/* 파이프라인 사전 검증:
 *  - 각 세그먼트가 유효 토큰을 가지는지
 *  - alias 확장 후 실제로 실행 가능한 명령인지(resolve)
 * 의도: 실행 전에 모든 에러를 보고해 흐름을 일관되게. */
static int precheck_pipeline_commands(char **segs, int cnt) {
  // verify each segment has at least one token and command exists (builtin or accessible).
  int any_error = 0;

  for (int i = 0; i < cnt; i++) {
    if (is_blank_or_spaces(segs[i])) {
      wsh_warn(EMPTY_PIPE_SEGMENT);
      return -1;
    }

    // parse to argv
    char **argv = (char **)xmalloc(sizeof(char *) * (MAX_ARGS + 1));
    int argc = 0;
    parseline_no_subst(segs[i], argv, &argc);

    if (argc == 0) {
      // report empty segment
      wsh_warn(EMPTY_PIPE_SEGMENT);
      for (int k = 0; k < argc; k++) free(argv[k]);
      free(argv);
      return -1;
    }

    expand_alias_first_token(&argv, &argc);

    // resolve
    char *path = NULL;
    int is_bi = 0;
    const int r = resolve_command(argv, &path, &is_bi);
    if (r != 0) {
      // resolve_command already printed error per spec
      any_error = 1;
    }

    if (path) free(path);
    for (int k = 0; k < argc; k++) free(argv[k]);
    free(argv);
  }

  if (any_error) return -1;
  return 0;
}

/* 파이프라인 실행:
 *  - 각 세그먼트마다 fork
 *  - i>0 이면 stdin=왼쪽 파이프, i<last 이면 stdout=오른쪽 파이프
 *  - 자식: 필요 FD만 dup2 후 모든 파이프 FD 닫음(핵심: FD 누수 방지)
 *  - 부모: 모든 파이프 닫고 전 자식 wait
 * 실패 시: 가능한 한 많은 자원을 정리하고 실패 코드 반환. */
static int exec_pipeline(char **segs, int cnt) {
  int pipes[127][2]; // up to 128 segments -> 127 pipes
  for (int i = 0; i < cnt - 1; i++) {
    if (pipe(pipes[i]) < 0) {
      perror("pipe");
      return EXIT_FAILURE;
    }
  }

  pid_t *pids = (pid_t *)xmalloc(sizeof(pid_t) * cnt);
  int final_status = EXIT_SUCCESS;

  for (int i = 0; i < cnt; i++) {
    // parse & alias expand
    char **argv = (char **)xmalloc(sizeof(char *) * (MAX_ARGS + 1));
    int argc = 0;
    parseline_no_subst(segs[i], argv, &argc);

    // 방어: 빈 세그먼트가 나오면(이상 케이스) 즉시 정리 후 실패
    if (argc == 0) {
      for (int k = 0; k < argc; k++) free(argv[k]);
      free(argv);

      // 파이프 전부 닫고 pids free
      for (int j = 0; j < cnt - 1; j++) {
        close(pipes[j][0]);
        close(pipes[j][1]);
      }
      free(pids);
      return EXIT_FAILURE;
    }

    expand_alias_first_token(&argv, &argc);

    // resolve (사전점검에서 이미 보장되지만 재확인)
    char *path = NULL;
    int is_bi = 0;
    resolve_command(argv, &path, &is_bi);

    pid_t pid = fork();
    if (pid < 0) {
      perror("fork");
      for (int k = 0; k < argc; k++) free(argv[k]);
      free(argv);
      if (path) free(path);
      final_status = EXIT_FAILURE;
      break;
    }

    if (pid == 0) {
      // child: 파이프 연결
      if (i > 0) {
        if (dup2(pipes[i - 1][0], STDIN_FILENO) < 0) { perror("dup2"); _exit(1); }
      }
      if (i < cnt - 1) {
        if (dup2(pipes[i][1], STDOUT_FILENO) < 0) { perror("dup2"); _exit(1); }
      }

      // 모든 파이프 fd 닫기
      for (int j = 0; j < cnt - 1; j++) {
        close(pipes[j][0]);
        close(pipes[j][1]);
      }

      if (is_bi) {
        // 파이프 안에서 빌트인을 실행 → stdout/stderr 리다이렉션 반영됨
        int code = run_builtin(argc, argv);
        _exit(code == EXIT_SUCCESS ? 0 : 1);
      } else {
        execv(path, argv);
        perror("execv");
        _exit(1);
      }
    }

    // parent
    pids[i] = pid;

    for (int k = 0; k < argc; k++) free(argv[k]);
    free(argv);
    if (path) free(path);
  }

  // 부모: 파이프 닫기(중요: 자식 종료 감지 위해 모든 복사본 닫아야 함)
  for (int i = 0; i < cnt - 1; i++) {
    close(pipes[i][0]);
    close(pipes[i][1]);
  }

  // wait all
  for (int i = 0; i < cnt; i++) {
    int status = 0;
    if (waitpid(pids[i], &status, 0) < 0) {
      perror("waitpid");
      final_status = EXIT_FAILURE;
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      final_status = EXIT_FAILURE; // 어느 하나라도 실패하면 전체 실패
    }
  }

  free(pids);
  return final_status;
}

/***************************************************
 * Command dispatch (one line)
 *
 * 한 줄 입력 처리 파이프라인:
 *  1) 파이프 분할(split_pipeline)
 *  2) 단일 명령 → 빌트인 or 외부 실행
 *  3) 파이프라인 → 사전검증 + exec_pipeline
 *  4) 실행 후 history_da에 원문(끝 개행 제거) 저장
 * 주의: history는 "실행 결과와 무관하게" 입력을 기록.
 ***************************************************/
static int run_line(const char *line_raw) {
  if (!line_raw || is_blank_or_spaces(line_raw)) return EXIT_SUCCESS;

  int ret = EXIT_SUCCESS;

  // 공통 변수
  char **argv = NULL; // 단일 세그먼트용 argv
  int argc = 0;
  char **segs = NULL; // 파이프 분할 결과
  int sc = 0;

  // 1) 파이프 분할
  if (split_pipeline(line_raw, &segs, &sc) != 0) {
    ret = EXIT_FAILURE;
    goto post_exec;
  }

  if (sc <= 0) {
    ret = EXIT_SUCCESS;
    goto post_exec;
  }

  // 2) 단일 명령
  if (sc == 1) {
    argv = (char **)malloc(sizeof(char *) * (MAX_ARGS + 1));
    if (!argv) {
      perror("malloc");
      ret = EXIT_FAILURE;
      goto post_exec;
    }

    parseline_no_subst(segs[0], argv, &argc);
    if (argc == 0) {
      ret = EXIT_SUCCESS;
      goto post_exec;
    }

    expand_alias_first_token(&argv, &argc);
    {
      int bi = run_builtin(argc, argv);
      ret = (bi != -1) ? bi : exec_external(argv);
    }
    goto post_exec;
  }

  // 3) 파이프라인
  if (precheck_pipeline_commands(segs, sc) != 0) {
    ret = EXIT_FAILURE;
    goto post_exec;
  }
  ret = exec_pipeline(segs, sc);

post_exec:
  // ----- 실행 '후' 기록: 개행 제거 버전 저장(출력 포맷 일관)
  {
    size_t L = strlen(line_raw);
    char *tmp = NULL;

    if (L && line_raw[L - 1] == '\n') {
      // 끝의 '\n'을 뺀 길이만큼 할당 (널 포함)
      tmp = (char *)malloc(L);
      if (!tmp) {
        perror("malloc");
      } else {
        memcpy(tmp, line_raw, L - 1);
        tmp[L - 1] = '\0';
      }
    } else {
      // 줄바꿈이 없으면 그대로 복사(임시 버퍼)
      size_t n = L + 1;
      tmp = (char *)malloc(n);
      if (!tmp) {
        perror("malloc");
      } else {
        memcpy(tmp, line_raw, n);
      }
    }

    if (tmp) {
      da_put(history_da, tmp); // 내부 복제 가정 → 즉시 free 안전
      free(tmp);
    }
  }

  // 5) 공통 정리
  if (argv) {
    for (int i = 0; i < argc; i++) free(argv[i]);
    free(argv);
    argv = NULL;
  }
  if (segs) {
    free_segments(segs, sc);
    segs = NULL;
  }

  rc = ret;
  fflush(stdout);
  fflush(stderr);
  return ret;
}

/***************************************************
 * Modes of Execution
 ***************************************************/
/* 인터랙티브 모드:
 *  - 라인 버퍼링(stdout), no-buffer(stderr)로 즉시성 확보
 *  - EOF/에러 시 루프 종료 → rc 유지 후 리턴 */
void interactive_main(void) {
  // line buffering flush tip
  setvbuf(stdout, NULL, _IOLBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);

  char buf[MAX_LINE + 2];

  while (1) {
    fputs(PROMPT, stdout);
    fflush(stdout);

    if (!fgets(buf, sizeof(buf), stdin)) {
      if (ferror(stdin)) {
        // fgets error
        fputs("fgets error\n", stderr);
        rc = EXIT_FAILURE;
      }
      break; // EOF or error → exit interactive
    }
    run_line(buf);
  }
}

/* 배치 모드:
 *  - 프롬프트 없이 각 라인 처리
 *  - getline 사용: 긴 라인 안전 처리
 *  - 파일 읽기 에러 시 perror + rc 실패 설정 */
int batch_main(const char *script_file) {
  FILE *fp = fopen(script_file, "r");
  if (!fp) {
    perror("fopen");
    return EXIT_FAILURE;
  }

  char *line = NULL;
  size_t n = 0;
  ssize_t r;

  while ((r = getline(&line, &n, fp)) != -1) {
    // do not print prompt in batch mode
    // execute
    run_line(line);
  }

  if (ferror(fp)) {
    // read error: spec for fgets in interactive; for batch we can just perror
    perror("getline");
    rc = EXIT_FAILURE;
  }

  free(line);
  fclose(fp);
  return rc;
}

/***************************************************
 * Parsing (provided) — unchanged below
 *
 * 제약/행동:
 *  - 토큰 구분자는 공백(' ') 고정(탭 등은 사전 처리 필요할 수 있음)
 *  - 단일 인용부호('...')만 지원. 닫힘 따옴표 없으면 에러 메시지 후 빈 argv.
 *  - 마지막에 강제로 공백 추가하여 파서 단순화.
 *  - 반환: argv[0..count-1]=strdup 토큰, argv[count]=NULL, *argc=count
 * 소유권: 호출자 free 필요.
 ***************************************************/
void parseline_no_subst(const char *cmdline, char **argv, int *argc) {
  if (!cmdline) {
    *argc = 0;
    argv[0] = NULL;
    return;
  }

  char *buf = strdup(cmdline);
  if (!buf) {
    perror("strdup");
    clean_exit(EXIT_FAILURE);
  }

  /* Replace trailing newline with space */
  const size_t len = strlen(buf);
  if (len > 0 && buf[len - 1] == '\n')
    buf[len - 1] = ' ';
  else {
    char *new_buf = realloc(buf, len + 2);
    if (!new_buf) {
      perror("realloc");
      free(buf);
      clean_exit(EXIT_FAILURE);
    }
    buf = new_buf;
    strcat(buf, " ");
  }

  int count = 0;
  char *p = buf;

  while (*p && *p == ' ') p++; /* skip leading spaces */
  while (*p) {
    char *token_start = p;
    char *token = NULL;

    if (*p == '\'') {
      token_start = ++p;
      token = strchr(p, '\'');
      if (!token) {
        /* Handle missing closing quote - Print `Missing closing quote` to stderr */
        wsh_warn(MISSING_CLOSING_QUOTE);
        free(buf);
        for (int i = 0; i < count; i++) free(argv[i]);
        *argc = 0;
        argv[0] = NULL;
        return;
      }
      *token = '\0';
      p = token + 1;
    } else {
      token = strchr(p, ' ');
      if (!token) break;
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
    while (*p && (*p == ' ')) p++;
  }

  argv[count] = NULL;
  *argc = count;
  free(buf);
}

/***************************************************
 * main — slight init extension
 *
 * 초기화:
 *  - alias_hm/histry_da 생성
 *  - PATH="/bin"으로 기본화(스펙 가정)
 * 모드:
 *  - 인자 0개: 인터랙티브
 *  - 인자 1개: 배치 파일
 *  - 2개 이상: 사용법 경고
 * 종료:
 *  - wsh_free()로 정리 후 rc 반환
 ***************************************************/
int main(int argc, char **argv) {
  alias_hm = hm_create();
  history_da = da_create(16);
  setenv("PATH", "/bin", 1);

  if (argc > 2) {
    wsh_warn(INVALID_WSH_USE);
    return EXIT_FAILURE;
  }

  switch (argc) {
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

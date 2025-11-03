// 실행 .\sic_parse.exe inst.data.txt 2-1.sic

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------- 설정 상수 ----------------------------
#define MAX_LINES 5000
#define MAX_OPERAND 3
#define MAX_INST 256
#define MAX_LINE_LEN 1024
#define MAX_SYMBOLS 1000

// ---------------------------- 자료구조 ----------------------------
typedef struct token_unit {
  char *label;                   // nullable (동적할당)
  char *operator;                // nullable (동적할당)
  char operand[MAX_OPERAND][20]; // 최대 3개, 각 19자 + NUL
  int operand_count;             // 실제 파싱된 operand 개수
  char comment[100];             // trailing 코멘트 ('.' 이후)
  bool is_comment_line;          // 라인 선두가 '.'인지
  int lineno;                    // 원본 라인 번호(1-base)
  unsigned int address;          // 위치 카운터 (16진수 주소)
  unsigned int object_code;      // 생성된 오브젝트 코드 (3바이트)
  bool has_object_code;          // 오브젝트 코드가 있는지 여부
} token;

typedef struct symbol_entry {
  char name[64];
  unsigned int address;
} symbol_entry;

typedef struct inst_unit {
  char str[16];     // mnemonic
  char cls[4];      // class(M, RR, R, RN, N, -, ...)
  int format;       // 0,1,2,3,4 등 (0은 directive 등)
  unsigned char op; // opcode(바이트)
  int ops;          // 예상 피연산자 개수(휴리스틱)
} inst;

// ---------------------------- 전역 테이블 ----------------------------
static token *token_table[MAX_LINES];
static int token_count = 0;

static inst inst_table[MAX_INST];
static int inst_index = 0;

static symbol_entry symbol_table[MAX_SYMBOLS];
static int symbol_count = 0;

static unsigned int start_address = 0; // START 지시어의 시작 주소

// ---------------------------- 유틸리티 ----------------------------
/**
 * 문자열 복사 함수 (동적 할당)
 * @param s 복사할 문자열
 * @return 새로 할당된 문자열 포인터, 실패 시 NULL
 */
static char *strdup2(const char *s) {
  if (!s)
    return NULL;
  size_t n = strlen(s);
  char *p = (char *)malloc(n + 1);
  if (!p) {
    perror("malloc");
    exit(1);
  }
  memcpy(p, s, n + 1);
  return p;
}

/**
 * 문자열 오른쪽 공백 제거 (개행, 캐리지리턴, 스페이스, 탭)
 * @param s 처리할 문자열 (in-place 수정)
 */
static void rstrip(char *s) {
  if (!s)
    return;
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' ||
                   s[n - 1] == '\t')) {
    s[--n] = '\0';
  }
}

/**
 * 문자열 왼쪽 공백 제거 (in-place, 포인터만 이동)
 * @param ps 문자열 포인터의 포인터 (포인터를 직접 수정)
 */
static void lstrip_inplace(char **ps) {
  char *s = *ps;
  if (!s)
    return;
  while (*s == ' ' || *s == '\t')
    s++;
  *ps = s;
}

/**
 * 문자열 양쪽 공백 제거
 * @param s 처리할 문자열 (in-place 수정)
 */
static void trim(char *s) {
  if (!s)
    return;
  rstrip(s);
  char *p = s;
  lstrip_inplace(&p);
  if (p != s)
    memmove(s, p, strlen(p) + 1);
}

/**
 * 문자열을 대문자로 변환
 * @param s 변환할 문자열 (in-place 수정)
 */
static void strtoupper(char *s) {
  for (; *s; ++s)
    *s = (char)toupper((unsigned char)*s);
}

/**
 * 탭 문자를 공백으로 변환
 * @param s 처리할 문자열 (in-place 수정)
 */
static void replace_tabs_with_space(char *s) {
  for (; *s; ++s)
    if (*s == '\t')
      *s = ' ';
}

/**
 * 연속된 공백을 하나의 공백으로 축소
 * @param s 처리할 문자열 (in-place 수정)
 */
static void collapse_spaces(char *s) {
  // 다중 공백을 한 칸으로 축소 (문장 전체에서)
  char *d = s;
  int in_space = 0;
  for (; *s; ++s) {
    if (*s == ' ') {
      if (!in_space) {
        *d++ = ' ';
        in_space = 1;
      }
    } else {
      *d++ = *s;
      in_space = 0;
    }
  }
  *d = '\0';
}

/**
 * 라인에서 첫 번째 '.' 이후를 주석으로 분리
 * @param line 처리할 라인 ('.' 이후는 '\0'으로 종료됨)
 * @param out_comment 주석이 저장될 버퍼
 * @param outsz 주석 버퍼 크기
 * @return 수정된 line 포인터
 */
static char *split_trailing_comment(char *line, char *out_comment,
                                    size_t outsz) {
  char *dot = strchr(line, '.');
  if (dot) {
    // dot 이전은 유효 텍스트, dot 이후는 코멘트
    *dot = '\0';
    ++dot;
    while (*dot == ' ' || *dot == '\t')
      ++dot;
    if (out_comment && outsz > 0) {
      strncpy(out_comment, dot, outsz - 1);
      out_comment[outsz - 1] = '\0';
    }
  } else {
    if (out_comment && outsz > 0)
      out_comment[0] = '\0';
  }
  return line;
}

/**
 * 피연산자 문자열을 콤마(,) 기준으로 분리
 * @param rest 피연산자 문자열
 * @param out_ops 분리된 피연산자가 저장될 배열
 * @return 분리된 피연산자 개수 (최대 MAX_OPERAND)
 */
static int split_operands(char *rest, char out_ops[MAX_OPERAND][20]) {
  int count = 0;
  char *p = rest;
  while (p && *p) {
    // 다음 토큰 추출
    while (*p == ' ' || *p == '\t')
      ++p;
    if (*p == '\0')
      break;
    char *comma = strchr(p, ',');
    char tmp[128];
    if (comma) {
      size_t n = (size_t)(comma - p);
      if (n >= sizeof(tmp))
        n = sizeof(tmp) - 1;
      memcpy(tmp, p, n);
      tmp[n] = '\0';
      p = comma + 1;
    } else {
      strncpy(tmp, p, sizeof(tmp) - 1);
      tmp[sizeof(tmp) - 1] = '\0';
      p = NULL;
    }
    trim(tmp);
    if (tmp[0]) {
      if (count < MAX_OPERAND) {
        strncpy(out_ops[count], tmp, 19);
        out_ops[count][19] = '\0';
        count++;
      }
    }
  }
  return count;
}

// ---------------------------- inst.data 로더 ----------------------------
/**
 * 명령어 클래스와 포맷으로부터 예상 피연산자 개수 추론
 * @param mn 명령어 니모닉
 * @param cls 명령어 클래스 (M, RR, R, RN, N, -)
 * @param format 명령어 포맷 (0, 1, 2, 3, 4)
 * @return 예상 피연산자 개수
 */
static int infer_ops_from_cls(const char *mn, const char *cls, int format) {
  // 기본값
  int ops = 1;

  if (strcmp(cls, "RR") == 0)
    return 2; // ex) COMPR r1,r2
  if (strcmp(cls, "RN") == 0)
    return 2; // ex) SHIFTL r1,n
  if (strcmp(cls, "R") == 0)
    return 1; // ex) CLEAR r
  if (strcmp(cls, "N") == 0)
    return 1; // ex) SVC n
  if (strcmp(cls, "-") == 0) {
    // format 1 명령들(FIX/FLOAT/NORM/SIO/TIO/HIO 등) -> 0 operand
    if (format == 1)
      return 0;
    // RSUB은 format 3이지만 0 operand
    if (strcmp(mn, "RSUB") == 0)
      return 0;
    return 1; // 안전망
  }

  // 지시어류 (format==0): 대체로 1개 (START, END, BYTE, WORD, RESB, RESW, EQU,
  // EXT..., CSECT, LTORG)
  if (format == 0) {
    if (strcmp(mn, "START") == 0)
      return 1;
    if (strcmp(mn, "END") == 0)
      return 1; // or 0
    if (strcmp(mn, "BYTE") == 0)
      return 1;
    if (strcmp(mn, "WORD") == 0)
      return 1;
    if (strcmp(mn, "RESB") == 0)
      return 1;
    if (strcmp(mn, "RESW") == 0)
      return 1;
    if (strcmp(mn, "EQU") == 0)
      return 1;
    if (strcmp(mn, "EXTDEF") == 0 || strcmp(mn, "EXTREF") == 0)
      return 1; // comma list 가능
    if (strcmp(mn, "CSECT") == 0)
      return 0;
    if (strcmp(mn, "LTORG") == 0)
      return 0;
    return 1;
  }

  // 메모리류(M): 보통 1개
  if (strcmp(cls, "M") == 0)
    return 1;

  return ops;
}

/**
 * inst.data 파일에서 명령어 테이블 로드
 * 파일 형식: "MNEMONIC  CLASS  FORMAT  OPCHEX" (공백으로 구분)
 * @param path inst.data 파일 경로
 */
static void load_inst_table(const char *path) {
  FILE *fp = fopen(path, "r");
  if (!fp) {
    perror(path);
    exit(1);
  }
  char line[MAX_LINE_LEN];
  int ln = 0;
  while (fgets(line, sizeof(line), fp)) {
    ++ln;
    rstrip(line);
    if (line[0] == '\0')
      continue;
    if (line[0] == '#')
      continue; // 주석 허용
    // 필드: MNEMONIC  CLASS  FORMAT  OPCHEX
    char mn[32] = {0}, cls[8] = {0}, fmt[8] = {0}, ophex[16] = {0};
    // 공백/탭 무시하고 스캔
    if (sscanf(line, " %31s %7s %7s %15s", mn, cls, fmt, ophex) != 4) {
      // 무시 가능한 라인
      continue;
    }
    strtoupper(mn);
    strtoupper(cls);
    // format: 10진 정수로 가정
    int format = atoi(fmt);
    // ophex: hex 문자열
    unsigned int opv = 0;
    if (sscanf(ophex, "%x", &opv) != 1) {
      fprintf(stderr, "inst.data parse warning (line %d): bad opcode '%s'\n",
              ln, ophex);
      continue;
    }
    if (inst_index >= MAX_INST) {
      fprintf(stderr, "inst_table overflow\n");
      break;
    }
    inst *e = &inst_table[inst_index++];
    memset(e, 0, sizeof(*e));
    strncpy(e->str, mn, sizeof(e->str) - 1);
    strncpy(e->cls, cls, sizeof(e->cls) - 1);
    e->format = format;
    e->op = (unsigned char)(opv & 0xFF);
    e->ops = infer_ops_from_cls(e->str, e->cls, e->format);
  }
  fclose(fp);
}

/**
 * 명령어 테이블에서 니모닉으로 명령어 정보 검색
 * @param mnemonic 검색할 명령어 니모닉 (대소문자 무시)
 * @return 명령어 정보 포인터, 없으면 NULL
 */
static const inst *find_inst(const char *mnemonic) {
  if (!mnemonic)
    return NULL;
  char key[32];
  strncpy(key, mnemonic, sizeof(key) - 1);
  key[sizeof(key) - 1] = '\0';
  strtoupper(key);
  for (int i = 0; i < inst_index; i++) {
    if (strcmp(inst_table[i].str, key) == 0)
      return &inst_table[i];
  }
  return NULL;
}

// ---------------------------- 심볼 테이블 관리 ----------------------------
/**
 * 심볼 테이블에 레이블 추가 (중복 체크)
 * @param name 레이블 이름
 * @param address 레이블의 주소 값
 */
static void add_symbol(const char *name, unsigned int address) {
  if (!name || symbol_count >= MAX_SYMBOLS)
    return;
  char key[64];
  strncpy(key, name, sizeof(key) - 1);
  key[sizeof(key) - 1] = '\0';
  strtoupper(key);
  for (int i = 0; i < symbol_count; i++) {
    if (strcmp(symbol_table[i].name, key) == 0)
      return; // 이미 존재
  }
  strncpy(symbol_table[symbol_count].name, key,
          sizeof(symbol_table[symbol_count].name) - 1);
  symbol_table[symbol_count].address = address;
  symbol_count++;
}

/**
 * 심볼 테이블에서 레이블 이름으로 주소 검색
 * @param name 검색할 레이블 이름 (대소문자 무시)
 * @return 레이블의 주소 값, 없으면 0
 */
static unsigned int find_symbol(const char *name) {
  if (!name)
    return 0;
  char key[64];
  strncpy(key, name, sizeof(key) - 1);
  key[sizeof(key) - 1] = '\0';
  strtoupper(key);
  for (int i = 0; i < symbol_count; i++) {
    if (strcmp(symbol_table[i].name, key) == 0)
      return symbol_table[i].address;
  }
  return 0; // 심볼을 찾지 못함
}

// ---------------------------- 입력 소스 파싱 ----------------------------
/**
 * 문자열이 공백만 있는지 확인
 * @param s 확인할 문자열
 * @return 공백만 있으면 true, 아니면 false
 */
static bool is_blank_or_only_spaces(const char *s) {
  while (*s) {
    if (!isspace((unsigned char)*s))
      return false;
    ++s;
  }
  return true;
}

// ---------------------------- 위치 카운터 계산 (1패스)
// ----------------------------
/**
 * 명령어 또는 지시어의 메모리 크기 계산
 * @param info 명령어 정보 (없으면 NULL)
 * @param t 토큰 정보
 * @return 바이트 단위 크기
 *   - Format 1: 1바이트
 *   - Format 2: 2바이트
 *   - Format 3: 3바이트
 *   - Format 4: 4바이트
 *   - BYTE: 피연산자에 따라 (C'...'는 문자열 길이, X'...'는 헥스 바이트 수)
 *   - WORD: 3바이트
 *   - RESB: 피연산자 값만큼 바이트
 *   - RESW: 피연산자 값 * 3 바이트
 */
static unsigned int calculate_format_size(const inst *info, const token *t) {
  if (!info || !t || !t->operator)
    return 0;

  int format = info->format;
  if (format == 1)
    return 1;
  if (format == 2)
    return 2;
  if (format == 3)
    return 3;
  if (format == 4)
    return 4;

  // 지시어 처리
  char op[64];
  strncpy(op, t->operator, sizeof(op) - 1);
  op[sizeof(op) - 1] = '\0';
  strtoupper(op);

  if (strcmp(op, "BYTE") == 0) {
    if (t->operand_count > 0) {
      const char *opnd = t->operand[0];
      if (opnd[0] == 'C' && opnd[1] == '\'') {
        // C'...' 형태: 문자열 길이
        const char *p = opnd + 2;
        int len = 0;
        while (*p && *p != '\'')
          p++, len++;
        return len;
      } else if (opnd[0] == 'X' && opnd[1] == '\'') {
        // X'...' 형태: 헥스 바이트, 2자당 1바이트
        const char *p = opnd + 2;
        int len = 0;
        while (*p && *p != '\'')
          p++, len++;
        return (len + 1) / 2;
      } else {
        // 숫자 리터럴
        return 1;
      }
    }
    return 1;
  }
  if (strcmp(op, "WORD") == 0)
    return 3;
  if (strcmp(op, "RESB") == 0) {
    if (t->operand_count > 0) {
      unsigned int val = 0;
      sscanf(t->operand[0], "%x", &val);
      if (val == 0)
        sscanf(t->operand[0], "%u", &val);
      return val;
    }
    return 0;
  }
  if (strcmp(op, "RESW") == 0) {
    if (t->operand_count > 0) {
      unsigned int val = 0;
      sscanf(t->operand[0], "%x", &val);
      if (val == 0)
        sscanf(t->operand[0], "%u", &val);
      return val * 3;
    }
    return 0;
  }

  return 0;
}

/**
 * 1패스: 위치 카운터 계산 및 심볼 테이블 생성
 * - START 지시어에서 시작 주소 읽기
 * - 각 명령어/지시어의 크기에 따라 위치 카운터 증가
 * - 레이블이 있으면 심볼 테이블에 추가
 * - 첫 번째 END 지시어는 출력하지 않음 (주석 라인으로 표시)
 */
static void pass1(void) {
  unsigned int locctr = 0;  // 위치 카운터 (Location Counter)
  bool start_found = false; // START 지시어 발견 여부
  bool end_found = false;   // END 지시어 발견 여부

  for (int i = 0; i < token_count; i++) {
    token *t = token_table[i];
    if (!t)
      continue;

    // 주석 라인은 건너뛰기 (주소는 설정하지 않음)
    if (t->is_comment_line) {
      t->address = 0;
      continue;
    }

    // END 지시어 이후는 주소만 계산하지 않음 (출력은 계속함)
    if (end_found) {
      t->address = 0;
      // 주석 라인 처리 (operator가 명령어가 아니면 주석으로)
      if (t->operator && !t->label && !t->is_comment_line) {
        const inst *inst_check = find_inst(t->operator);
        if (!inst_check) {
          char op_check[64];
          strncpy(op_check, t->operator, sizeof(op_check) - 1);
          op_check[sizeof(op_check) - 1] = '\0';
          strtoupper(op_check);
          if (strcmp(op_check, "START") != 0 && strcmp(op_check, "END") != 0 &&
              strcmp(op_check, "BYTE") != 0 && strcmp(op_check, "WORD") != 0 &&
              strcmp(op_check, "RESB") != 0 && strcmp(op_check, "RESW") != 0 &&
              strcmp(op_check, "EQU") != 0) {
            t->is_comment_line = true;
          }
        }
      }
      // 주소 계산은 하지 않지만 나머지 처리는 계속함
      // (주석 라인은 나중에 출력 단계에서 필터링됨)
    }

    // 빈 라인 건너뛰기
    if (!t->operator && !t->label) {
      t->address = 0;
      continue;
    }

    // START 지시어 처리
    if (t->operator) {
      char op[64];
      strncpy(op, t->operator, sizeof(op) - 1);
      op[sizeof(op) - 1] = '\0';
      strtoupper(op);

      // 특별 처리: "COPY START 1000" 형태에서 "COPY"가 operator로 파싱된 경우
      // 실제로는 "COPY"가 label이고 "START"가 operator여야 함
      if (!start_found && t->operand_count > 0) {
        char first_opnd[64];
        strncpy(first_opnd, t->operand[0], sizeof(first_opnd) - 1);
        first_opnd[sizeof(first_opnd) - 1] = '\0';
        strtoupper(first_opnd);

        // operand[0]이 "START"로 시작하는 경우 (예: "START 1000")
        if (strncmp(first_opnd, "START", 5) == 0) {
          // 첫 토큰(현재 operator)은 실제로 프로그램 이름(label)이므로 label로
          // 변경 예: operator="COPY" -> label="COPY", operator="START"
          if (t->label) {
            free(t->label);
          }
          t->label = strdup2(t->operator); // "COPY"를 label로 설정
          t->operator = strdup2("START");  // "START"를 operator로 설정

          // operand 처리: "START 1000" 형태를 파싱하여 시작 주소 추출
          char *space_in_opnd = strchr(t->operand[0], ' ');
          if (space_in_opnd) {
            // "START 1000" 형태: 공백 이후가 시작 주소 (16진수)
            sscanf(space_in_opnd + 1, "%x", &locctr);
            trim(space_in_opnd + 1);
            strncpy(t->operand[0], space_in_opnd + 1,
                    sizeof(t->operand[0]) - 1);
            t->operand[0][sizeof(t->operand[0]) - 1] = '\0';
            t->operand_count = 1; // operand는 시작 주소 하나만
          } else if (t->operand_count > 1) {
            // 두 번째 operand가 시작 주소 (예: operand[0]="START",
            // operand[1]="1000")
            sscanf(t->operand[1], "%x", &locctr);
            strncpy(t->operand[0], t->operand[1], sizeof(t->operand[0]));
            t->operand[0][sizeof(t->operand[0]) - 1] = '\0';
            t->operand_count = 1;
          } else {
            // operand가 "START"만 있는 경우는 주소가 없음 (시작 주소 0)
            locctr = 0;
            t->operand_count = 0;
          }
          start_address = locctr; // 전역 변수에 시작 주소 저장
          start_found = true;     // START 지시어 발견 표시
          t->address = locctr;    // 현재 위치 카운터를 주소로 설정
          continue;
        }
      }

      if (strcmp(op, "START") == 0) {
        if (t->operand_count > 0) {
          sscanf(t->operand[0], "%x", &locctr);
          start_address = locctr;
          start_found = true;
        }
        t->address = locctr;
        continue;
      }
      if (strcmp(op, "END") == 0) {
        t->address = 0; // END 지시어는 주소를 가지지 않음
        if (!end_found) {
          // 첫 번째 END 지시어는 프로그램 종료를 의미하지만 출력하지 않음
          // (중간에 있는 END는 주석처럼 처리)
          t->is_comment_line = true;
          end_found = true; // 이후 END는 그대로 출력됨
        }
        // 두 번째 이후의 END는 최종 END이므로 그대로 출력됨
        continue;
      }

      // operator가 명령어가 아니고 label도 없으면 주석 라인으로 처리
      // 예: "SUBROUTINE TO READ RECORD INTO BUFFER" 같은 라인
      if (t->operator && !t->label) {
        const inst *inst_check = find_inst(t->operator);
        if (!inst_check) {
          // 명령어 테이블에 없고, 지시어도 아니면 주석 라인으로 간주
          char op_check[64];
          strncpy(op_check, t->operator, sizeof(op_check) - 1);
          op_check[sizeof(op_check) - 1] = '\0';
          strtoupper(op_check);
          // 알려진 지시어인지 확인
          if (strcmp(op_check, "START") != 0 && strcmp(op_check, "END") != 0 &&
              strcmp(op_check, "BYTE") != 0 && strcmp(op_check, "WORD") != 0 &&
              strcmp(op_check, "RESB") != 0 && strcmp(op_check, "RESW") != 0 &&
              strcmp(op_check, "EQU") != 0) {
            // 지시어도 아니면 주석 라인으로 표시
            t->is_comment_line = true;
            t->address = 0;
            // 전체 라인을 comment로 저장 (operator + operand)
            // 예: "SUBROUTINE TO READ RECORD INTO BUFFER"
            char full_comment[256] = {0};
            snprintf(full_comment, sizeof(full_comment), "%s", t->operator);
            if (t->operand_count > 0) {
              for (int j = 0; j < t->operand_count; j++) {
                strncat(full_comment, " ",
                        sizeof(full_comment) - strlen(full_comment) - 1);
                strncat(full_comment, t->operand[j],
                        sizeof(full_comment) - strlen(full_comment) - 1);
              }
            }
            strncpy(t->comment, full_comment, sizeof(t->comment) - 1);
            t->comment[sizeof(t->comment) - 1] = '\0';
            continue;
          }
        }
      }
    }

    // START가 아직 찾지 못했는데 operator가 없는 경우 (프로그램 이름만 있는
    // 경우)
    if (!start_found && !t->operator && t->label) {
      // 프로그램 이름만 있는 라인은 건너뜀 (다음 라인에 START가 있을 것으로
      // 예상)
      continue;
    }

    // 라벨이 있으면 심볼 테이블에 추가
    // START 지시어를 만난 후에만 심볼 추가 (프로그램 시작 전 레이블은 무시)
    if (t->label && start_found && !end_found) {
      add_symbol(t->label, locctr);
    }

    // 위치 카운터를 현재 토큰의 주소로 설정
    t->address = locctr;

    // 명령어 또는 지시어의 크기를 계산하여 위치 카운터 증가
    // Format 1=1바이트, Format 2=2바이트, Format 3=3바이트, Format 4=4바이트
    // BYTE, WORD, RESB, RESW 지시어는 피연산자에 따라 크기 결정
    if (t->operator && !end_found) {
      const inst *info = find_inst(t->operator);
      unsigned int size = calculate_format_size(info, t);
      if (size > 0)
        locctr += size; // 다음 명령어의 주소 계산
    }
  }
}

// ---------------------------- 오브젝트 코드 생성 (2패스)
// ----------------------------
/**
 * 피연산자 문자열을 숫자 값으로 변환
 * @param opnd 피연산자 문자열
 * @return 변환된 값
 *   - X'...' 형태: 16진수 값
 *   - 심볼 이름: 심볼 테이블에서 주소 조회
 *   - 숫자: 16진수 또는 10진수로 해석
 */
static unsigned int parse_operand_value(const char *opnd) {
  if (!opnd)
    return 0;

  // X'...' 형태 (16진수)
  if (opnd[0] == 'X' && opnd[1] == '\'') {
    unsigned int val = 0;
    const char *p = opnd + 2;
    while (*p && *p != '\'') {
      int digit = 0;
      if (*p >= '0' && *p <= '9')
        digit = *p - '0';
      else if (*p >= 'A' && *p <= 'F')
        digit = *p - 'A' + 10;
      else if (*p >= 'a' && *p <= 'f')
        digit = *p - 'a' + 10;
      val = (val << 4) | digit;
      p++;
    }
    return val;
  }

  // C'...' 형태는 처리하지 않음 (BYTE에서 직접 처리)

  // 심볼 주소 찾기
  unsigned int sym_addr = find_symbol(opnd);
  if (sym_addr != 0)
    return sym_addr;

  // 숫자 (16진수 또는 10진수)
  unsigned int val = 0;
  if (sscanf(opnd, "%x", &val) == 1 || sscanf(opnd, "%u", &val) == 1)
    return val;

  return 0;
}

/**
 * 오브젝트 코드 생성
 * @param t 토큰 정보
 * @param info 명령어 정보
 * @param pc 프로그램 카운터 (현재 명령어의 주소)
 * @return 생성된 오브젝트 코드 (3바이트)
 *
 * Format별 처리:
 *   - Format 1: opcode (1바이트)
 *   - Format 2: opcode + r1,r2 (2바이트)
 *   - Format 3: opcode + nixbpe + disp (3바이트, PC 상대 주소)
 *   - Format 4: opcode + nixbpe + 주소 (4바이트, 확장 포맷)
 *   - BYTE: C'...' 또는 X'...' 또는 숫자
 *   - WORD: 3바이트 워드 값
 */
static unsigned int generate_object_code(const token *t, const inst *info,
                                         unsigned int pc) {
  if (!t || !info || !t->operator)
    return 0;

  int format = info->format;
  unsigned char opcode = info->op;

  // Format 1: 1바이트 (opcode만)
  if (format == 1) {
    return opcode;
  }

  // Format 2: 2바이트 (opcode + r1,r2)
  // 레지스터-레지스터 명령어 (예: COMPR, ADDR)
  // 오브젝트 코드: [opcode(8bit)][r1(4bit)][r2(4bit)]
  if (format == 2) {
    if (t->operand_count >= 1) {
      int r1 = 0, r2 = 0; // 레지스터 번호 (0-6)
      const char *op1 = t->operand[0];
      // 레지스터 이름을 레지스터 번호로 변환
      if (strcmp(op1, "A") == 0 || strcmp(op1, "0") == 0)
        r1 = 0;
      else if (strcmp(op1, "X") == 0 || strcmp(op1, "1") == 0)
        r1 = 1;
      else if (strcmp(op1, "L") == 0 || strcmp(op1, "2") == 0)
        r1 = 2;
      else if (strcmp(op1, "B") == 0 || strcmp(op1, "3") == 0)
        r1 = 3;
      else if (strcmp(op1, "S") == 0 || strcmp(op1, "4") == 0)
        r1 = 4;
      else if (strcmp(op1, "T") == 0 || strcmp(op1, "5") == 0)
        r1 = 5;
      else if (strcmp(op1, "F") == 0 || strcmp(op1, "6") == 0)
        r1 = 6;
      else
        sscanf(op1, "%d", &r1);

      if (t->operand_count >= 2) {
        const char *op2 = t->operand[1];
        if (strcmp(op2, "A") == 0 || strcmp(op2, "0") == 0)
          r2 = 0;
        else if (strcmp(op2, "X") == 0 || strcmp(op2, "1") == 0)
          r2 = 1;
        else if (strcmp(op2, "L") == 0 || strcmp(op2, "2") == 0)
          r2 = 2;
        else if (strcmp(op2, "B") == 0 || strcmp(op2, "3") == 0)
          r2 = 3;
        else if (strcmp(op2, "S") == 0 || strcmp(op2, "4") == 0)
          r2 = 4;
        else if (strcmp(op2, "T") == 0 || strcmp(op2, "5") == 0)
          r2 = 5;
        else if (strcmp(op2, "F") == 0 || strcmp(op2, "6") == 0)
          r2 = 6;
        else
          sscanf(op2, "%d", &r2);
      }

      // Format 2 오브젝트 코드: opcode(8비트) + r1(4비트) + r2(4비트)
      return (opcode << 8) | (r1 << 4) | r2;
    }
    // 피연산자가 없으면 opcode만 반환
    return opcode << 8;
  }

  // Format 3: 3바이트 (opcode + nixbpe + disp)
  // 메모리 참조 명령어의 표준 포맷 (예: LDA, STA, JSUB)
  // 오브젝트 코드: [opcode(6bit)][n][i][x][b][p][e][disp(12bit)]
  if (format == 3) {
    if (t->operand_count == 0) {
      // 피연산자가 없는 경우 (예: RSUB)
      // n=0, i=1, x=0, b=0, p=1, e=0, disp=0
      return (opcode << 16) | 0x030000;
    }

    const char *opnd = t->operand[0];
    bool indexed = false;         // 인덱스 주소 지정 여부
    unsigned int target_addr = 0; // 목표 주소 (심볼 또는 숫자)

    // 인덱스 주소 지정 확인 (',X' 형태)
    // 예: "BUFFER,X" -> indexed=true, 실제 주소는 BUFFER 주소에 X 레지스터 값
    // 추가
    char opnd_copy[64] = {0};
    strncpy(opnd_copy, opnd, sizeof(opnd_copy) - 1);
    opnd_copy[sizeof(opnd_copy) - 1] = '\0';

    size_t len = strlen(opnd_copy);
    if (len >= 2 && opnd_copy[len - 2] == ',' &&
        (opnd_copy[len - 1] == 'X' || opnd_copy[len - 1] == 'x')) {
      indexed = true;
      opnd_copy[len - 2] = '\0'; // ',X' 제거하여 실제 심볼 이름만 추출
      target_addr = parse_operand_value(opnd_copy);
    } else {
      target_addr = parse_operand_value(opnd);
    }

    // PC 상대 주소(displacement) 계산
    // Format 3은 12비트 displacement를 사용하므로 -2048 ~ 2047 범위
    unsigned int disp = 0;
    int diff = (int)target_addr - (int)(pc + 3); // PC는 다음 명령어 주소
    if (diff >= -2048 && diff <= 2047) {
      // PC 상대 주소 사용 (12비트 부호 있는 정수: -2048 ~ 2047)
      disp = diff & 0xFFF; // 하위 12비트만 사용
    } else {
      // PC 상대 주소가 범위를 벗어나면 절대 주소 사용
      if (target_addr <= 0xFFF) {
        disp = target_addr; // 12비트 범위 내의 절대 주소
      } else {
        // 절대 주소도 범위를 초과하면 0으로 설정
        disp = 0;
      }
    }

    // Format 3 오브젝트 코드 구성:
    // [opcode(6bit)][n][i][x][b][p][e][disp(12bit)]
    // n=0 (간접 주소 지정 없음), i=1 (직접 주소 지정)
    // x=indexed (인덱스 주소 지정 여부), b=0 (베이스 레지스터 사용 안 함)
    // p=1 (PC 상대 주소), e=0 (Format 3)
    unsigned int nixbpe = 0x3000; // 기본값: n=0, i=1, b=0, p=1, e=0
    if (indexed)
      nixbpe |= 0x8000; // x=1 비트 설정 (인덱스 주소 지정)

    // 최종 오브젝트 코드: opcode(상위 6비트) + nixbpe(4비트) + disp(12비트)
    return (opcode << 16) | nixbpe | (disp & 0xFFF);
  }

  // Format 4: 4바이트 (extended format, 확장 포맷)
  // Format 4는 20비트 절대 주소를 사용 (더 넓은 주소 범위)
  if (format == 4) {
    if (t->operand_count > 0) {
      const char *opnd = t->operand[0];
      unsigned int target_addr = parse_operand_value(opnd);
      // Format 4 오브젝트 코드 구성:
      // [opcode(6bit)][n][i][x][b][p][e][주소(20bit)]
      // n=0, i=1, x=0, b=0, p=0, e=1 (Format 4)
      unsigned int nixbpe = 0x1000; // n=0, i=1, x=0, b=0, p=0, e=1
      // 최종 오브젝트 코드: opcode(상위 6비트) + nixbpe(4비트) + 주소(20비트)
      return (opcode << 24) | nixbpe | (target_addr & 0xFFFFF);
    }
  }

  // 지시어: BYTE, WORD
  char op[64];
  strncpy(op, t->operator, sizeof(op) - 1);
  op[sizeof(op) - 1] = '\0';
  strtoupper(op);

  if (strcmp(op, "BYTE") == 0 && t->operand_count > 0) {
    const char *opnd = t->operand[0];
    if (opnd[0] == 'C' && opnd[1] == '\'') {
      // C'...' 형태: 첫 문자만 반환 (간단화, 전체 문자열은 pass2에서 처리)
      const char *p = opnd + 2;
      if (*p)
        return (unsigned char)*p;
      return 0;
    } else if (opnd[0] == 'X' && opnd[1] == '\'') {
      return parse_operand_value(opnd);
    } else {
      unsigned int val = 0;
      sscanf(opnd, "%x", &val);
      if (val == 0)
        sscanf(opnd, "%u", &val);
      return val & 0xFF;
    }
  }
  if (strcmp(op, "WORD") == 0 && t->operand_count > 0) {
    return parse_operand_value(t->operand[0]) & 0xFFFFFF;
  }

  return 0;
}

/**
 * 2패스: 오브젝트 코드 생성
 * - 각 토큰에 대해 명령어 정보를 찾아 오브젝트 코드 생성
 * - Format 1, 2, 3, 4 명령어 처리
 * - BYTE, WORD 지시어 처리
 */
static void pass2(void) {
  for (int i = 0; i < token_count; i++) {
    token *t = token_table[i];
    if (!t || t->is_comment_line || (!t->operator && !t->label))
      continue;

    if (t->operator) {
      const inst *info = find_inst(t->operator);
      if (info && info->format > 0) {
        unsigned int pc = t->address;
        unsigned int obj_code = generate_object_code(t, info, pc);
        if (obj_code != 0) {
          t->object_code = obj_code;
          t->has_object_code = true;
        }
      } else if (info && info->format == 0) {
        // 지시어 처리 (BYTE, WORD)
        char op[64];
        strncpy(op, t->operator, sizeof(op) - 1);
        op[sizeof(op) - 1] = '\0';
        strtoupper(op);
        if (strcmp(op, "BYTE") == 0 || strcmp(op, "WORD") == 0) {
          // BYTE, WORD는 출력 시 operand에서 직접 읽어 처리
          t->has_object_code = true;
        }
      } else if (!info) {
        // 명령어가 inst.data에 없는 경우 (지시어 등)
        char op[64];
        strncpy(op, t->operator, sizeof(op) - 1);
        op[sizeof(op) - 1] = '\0';
        strtoupper(op);
        if (strcmp(op, "BYTE") == 0 || strcmp(op, "WORD") == 0) {
          t->has_object_code = true;
        }
      }
    }
  }
}

/**
 * 어셈블리 소스 라인을 파싱하여 토큰으로 변환
 * @param raw 원본 라인 문자열
 * @param lineno 라인 번호 (1부터 시작)
 * @return 파싱된 토큰 포인터
 *
 * 파싱 규칙:
 *   - 라인 선두가 '.'이면 전체 주석 라인
 *   - 라인 선두 공백이 있으면 label 없음, 아니면 첫 토큰이 label
 *   - "COPY START 1000" 형태는 특별 처리 (COPY는 label, START는 operator)
 *   - 피연산자는 콤마(,)로 구분하여 최대 MAX_OPERAND개까지
 */
static token *parse_line_to_token(char *raw, int lineno) {
  token *t = (token *)calloc(1, sizeof(token));
  if (!t) {
    perror("calloc");
    exit(1);
  }
  t->lineno = lineno;

  // 원본 편집 사전 처리
  replace_tabs_with_space(raw);
  rstrip(raw);

  // 전체가 빈 줄
  if (raw[0] == '\0' || is_blank_or_only_spaces(raw)) {
    t->is_comment_line = false; // 빈 라인 취급
    return t;
  }

  // 라인 선두가 '.' 이면 전체 주석 라인
  char *p = raw;
  while (*p == ' ')
    ++p;
  if (*p == '.') {
    t->is_comment_line = true;
    // '.' 이후를 comment에 저장
    ++p;
    while (*p == ' ')
      ++p;
    strncpy(t->comment, p, sizeof(t->comment) - 1);
    t->comment[sizeof(t->comment) - 1] = '\0';
    return t;
  }

  // 토큰과 trailing comment 분리
  char work[MAX_LINE_LEN];
  strncpy(work, raw, sizeof(work) - 1);
  work[sizeof(work) - 1] = '\0';
  split_trailing_comment(work, t->comment, sizeof(t->comment));

  // label 유무 판정:
  // - 선두 공백/탭이면 label 없음, 아니면 첫 토큰을 label로
  // 원본 라인의 선두가 공백/탭인지 확인
  bool has_leading_space = (work[0] == ' ' || work[0] == '\t');

  char *s = work;
  lstrip_inplace(&s); // 선두 공백 제거

  // 공백을 하나로 축소 (라벨과 오퍼레이터 구분 쉽도록)
  collapse_spaces(s);

  char *first_space = strchr(s, ' ');
  if (first_space) {
    // 우선 첫 토큰 추출
    char first[128];
    size_t n = (size_t)(first_space - s);
    if (n > sizeof(first) - 1)
      n = sizeof(first) - 1;
    memcpy(first, s, n);
    first[n] = '\0';

    // 라벨 뒤에 남은 부분: operator + operands
    char *rest = first_space + 1;
    // 다시 한 번 공백 축소
    collapse_spaces(rest);

    if (has_leading_space) {
      // 선두 공백이 있었으므로 첫 토큰은 operator일 수 있지만,
      // rest에 "START"가 포함되어 있으면 first는 label
      char rest_upper[256];
      if (rest[0] != '\0' && strlen(rest) < sizeof(rest_upper)) {
        strncpy(rest_upper, rest, sizeof(rest_upper) - 1);
        rest_upper[sizeof(rest_upper) - 1] = '\0';
        strtoupper(rest_upper);
        if (strncmp(rest_upper, "START", 5) == 0) {
          // START 지시어가 포함된 경우: first는 label
          if (first[0] != '\0') {
            t->label = strdup2(first);
          }
          // rest에서 operator와 operand 분리
          char *sp2 = strchr(rest, ' ');
          if (sp2) {
            char op[64];
            size_t n2 = (size_t)(sp2 - rest);
            if (n2 > sizeof(op) - 1)
              n2 = sizeof(op) - 1;
            memcpy(op, rest, n2);
            op[n2] = '\0';
            t->operator = strdup2(op);
            char *ops = sp2 + 1;
            t->operand_count = split_operands(ops, t->operand);
          } else {
            t->operator = strdup2(rest);
          }
        } else {
          // 일반적인 경우: 선두 공백이 있어도, rest가 operator이면 first는
          // label rest에서 operator 확인
          char *sp2 = strchr(rest, ' ');
          if (sp2) {
            // rest에 공백이 있으면 첫 부분이 operator
            char op[64];
            size_t n2 = (size_t)(sp2 - rest);
            if (n2 > sizeof(op) - 1)
              n2 = sizeof(op) - 1;
            memcpy(op, rest, n2);
            op[n2] = '\0';
            trim(op);
            // operator가 명령어인지 확인
            char op_upper[64];
            strncpy(op_upper, op, sizeof(op_upper) - 1);
            op_upper[sizeof(op_upper) - 1] = '\0';
            strtoupper(op_upper);
            if (find_inst(op_upper)) {
              // rest의 첫 부분이 명령어이면, first는 label
              if (first[0] != '\0') {
                t->label = strdup2(first);
              }
              t->operator = strdup2(op);
              // 나머지는 피연산자
              char *ops = sp2 + 1;
              t->operand_count = split_operands(ops, t->operand);
            } else {
              // rest의 첫 부분이 명령어가 아니면, first는 operator
              if (first[0] != '\0') {
                t->operator = strdup2(first);
              }
              // 원래 operator를 free하고 새로운 operator로 교체
              if (t->operator) {
                free(t->operator);
              }
              t->operator = strdup2(op);
              // 나머지는 피연산자
              char *ops = sp2 + 1;
              t->operand_count = split_operands(ops, t->operand);
            }
          } else {
            // rest에 공백이 없으면 rest 전체가 operator일 수 있음
            char rest_trim[128];
            strncpy(rest_trim, rest, sizeof(rest_trim) - 1);
            rest_trim[sizeof(rest_trim) - 1] = '\0';
            trim(rest_trim);
            char rest_upper[128];
            strncpy(rest_upper, rest_trim, sizeof(rest_upper) - 1);
            rest_upper[sizeof(rest_upper) - 1] = '\0';
            strtoupper(rest_upper);
            if (find_inst(rest_upper)) {
              // rest가 명령어이면, first는 label
              if (first[0] != '\0') {
                t->label = strdup2(first);
              }
              t->operator = strdup2(rest_trim);
            } else {
              // rest가 명령어가 아니면, first는 operator, rest는 operand
              if (first[0] != '\0') {
                t->operator = strdup2(first);
              }
              t->operand_count = split_operands(rest, t->operand);
            }
          }
        }
      } else {
        // rest가 비어있으면 first는 operator
        if (first[0] != '\0') {
          t->operator = strdup2(first);
        }
      }
    } else {
      // 선두 공백이 없었으므로 첫 토큰은 label
      if (first[0] != '\0') {
        t->label = strdup2(first);
      }

      if (rest[0] != '\0') {
        // operator 추출
        char *sp2 = strchr(rest, ' ');
        if (sp2) {
          char op[64];
          size_t n2 = (size_t)(sp2 - rest);
          if (n2 > sizeof(op) - 1)
            n2 = sizeof(op) - 1;
          memcpy(op, rest, n2);
          op[n2] = '\0';
          t->operator = strdup2(op);
          // 나머지는 피연산자 문자열
          char *ops = sp2 + 1;
          t->operand_count = split_operands(ops, t->operand);
        } else {
          // rest 전체가 operator
          t->operator = strdup2(rest);
        }
      }
    }
  } else {
    // 공백이 없으면 단일 토큰
    if (has_leading_space) {
      // 선두 공백이 있었으므로 operator로 취급
      if (s[0] != '\0') {
        t->operator = strdup2(s);
      }
    } else {
      // 선두 공백이 없었으므로 label 또는 operator
      // 일반적으로 단일 토큰은 operator로 취급하되,
      // 다음 라인에서 사용될 수 있으므로 operator로 처리
      if (s[0] != '\0') {
        t->operator = strdup2(s);
      }
    }
  }

  return t;
}

// ---------------------------- 출력 ----------------------------
/**
 * 출력 테이블 헤더 출력
 */
static void print_header(void) {
  printf("%-6s | %-8s | %-10s | %-10s | %-22s | %s\n", "Line#", "Address",
         "Label", "Operator", "Operand", "Object Code");
  printf("%s\n",
         "----------------------------------------------------------------"
         "------------------------");
}

/**
 * 토큰 정보를 한 행으로 출력
 * @param t 토큰 정보
 * @param info 명령어 정보 (NULL 가능)
 * @param show_comment_lines 주석 라인 출력 여부
 *
 * 출력 형식:
 *   Line# | Address | Label | Operator | Operand | Object Code
 *
 * - 주석 라인은 show_comment_lines가 false면 출력하지 않음
 * - END 지시어는 주소를 출력하지 않음
 * - Format에 따라 오브젝트 코드 형식 변경 (1바이트~4바이트)
 */
static void print_token_row(const token *t, const inst *info,
                            bool show_comment_lines) {
  if (!t)
    return;

  // 코멘트 라인은 옵션에 따라 출력/생략
  if (t->is_comment_line && !show_comment_lines)
    return;

  // 빈 라인은 출력하지 않음
  if (!t->operator && !t->label && !t->is_comment_line)
    return;

  char ops_join[64] = {0};
  if (t->operand_count > 0) {
    for (int i = 0; i < t->operand_count; i++) {
      if (i)
        strncat(ops_join, ", ", sizeof(ops_join) - strlen(ops_join) - 1);
      strncat(ops_join, t->operand[i], sizeof(ops_join) - strlen(ops_join) - 1);
    }
  }

  // 주소 출력 (16진수)
  char addr_str[16] = "";
  if (t->operator || t->label) {
    // END 지시어는 주소를 출력하지 않음
    if (t->operator && strcmp(t->operator, "END") == 0) {
      addr_str[0] = '\0';
    } else if (t->address != 0 ||
               (t->operator && strcmp(t->operator, "START") == 0)) {
      snprintf(addr_str, sizeof(addr_str), "%04X", t->address);
    } else {
      // 주소가 0인 경우 (START 이전 또는 주석 라인)
      addr_str[0] = '\0';
    }
  }

  // 오브젝트 코드 출력
  char obj_str[16] = "";
  if (t->has_object_code || (t->operator && t->operator[0])) {
    const inst *i = info;
    if (i && i->format > 0) {
      // 명령어 (Format 1, 2, 3, 4)
      int format = i->format;
      if (format == 1) {
        // Format 1: 1바이트
        snprintf(obj_str, sizeof(obj_str), "%02X", t->object_code & 0xFF);
      } else if (format == 2) {
        // Format 2: 2바이트
        snprintf(obj_str, sizeof(obj_str), "%04X", t->object_code & 0xFFFF);
      } else if (format == 3) {
        // Format 3: 3바이트
        snprintf(obj_str, sizeof(obj_str), "%06X", t->object_code & 0xFFFFFF);
      } else if (format == 4) {
        // Format 4: 4바이트
        snprintf(obj_str, sizeof(obj_str), "%08X", t->object_code);
      }
    } else if (t->operator) {
      // 지시어: BYTE, WORD (operand에서 직접 읽음)
      char op[64];
      strncpy(op, t->operator, sizeof(op) - 1);
      op[sizeof(op) - 1] = '\0';
      strtoupper(op);
      if (strcmp(op, "BYTE") == 0 && t->operand_count > 0) {
        const char *opnd = t->operand[0];
        if (opnd[0] == 'X' && opnd[1] == '\'') {
          // X'...' 형태: 헥스 문자열을 그대로 출력
          const char *p = opnd + 2;
          int pos = 0;
          while (*p && *p != '\'' && pos < sizeof(obj_str) - 1) {
            obj_str[pos++] = *p++;
          }
          obj_str[pos] = '\0';
        } else if (opnd[0] == 'C' && opnd[1] == '\'') {
          // C'...' 형태: 문자열을 16진수로 변환
          const char *p = opnd + 2;
          int pos = 0;
          while (*p && *p != '\'' && pos < sizeof(obj_str) - 1) {
            snprintf(obj_str + pos, sizeof(obj_str) - pos, "%02X",
                     (unsigned char)*p);
            pos = strlen(obj_str);
            p++;
          }
        } else {
          // 숫자 리터럴
          unsigned int val = 0;
          sscanf(opnd, "%x", &val);
          if (val == 0)
            sscanf(opnd, "%u", &val);
          snprintf(obj_str, sizeof(obj_str), "%02X", val & 0xFF);
        }
      } else if (strcmp(op, "WORD") == 0 && t->operand_count > 0) {
        unsigned int val = parse_operand_value(t->operand[0]);
        snprintf(obj_str, sizeof(obj_str), "%06X", val & 0xFFFFFF);
      }
    }
  }

  printf("%-6d | %-8s | %-10s | %-10s | %-22s | %s\n", t->lineno, addr_str,
         t->label ? t->label : "", t->operator ? t->operator : "", ops_join,
         obj_str);
}

// ---------------------------- 메인 ----------------------------
/**
 * 메인 함수
 * 프로그램 실행 흐름:
 *   1. 명령행 인자 파싱 및 검증
 *   2. inst.data 파일 로드 (OPCODE 테이블)
 *   3. 소스 파일 라인별 파싱 (token 생성)
 *   4. 1패스: 위치 카운터 계산 및 심볼 테이블 생성
 *   5. 2패스: 오브젝트 코드 생성
 *   6. 결과 출력 (테이블 형태)
 *   7. 메모리 해제
 *
 * @param argc 명령행 인자 개수
 * @param argv 명령행 인자 배열
 *   - argv[1]: inst.data 파일 경로
 *   - argv[2]: SIC 어셈블리 소스 파일 경로
 *   - argv[3]: (선택) "--show-comments" - 주석 라인도 출력
 * @return 프로그램 종료 코드 (0: 성공, 1: 오류)
 */
int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr,
            "Usage: %s <inst.data path> <source.asm path> [--show-comments]\n",
            argv[0]);
    return 1;
  }
  const char *inst_path = argv[1]; // OPCODE 테이블 파일 경로
  const char *src_path = argv[2];  // SIC 어셈블리 소스 파일 경로
  bool show_comment_lines = false; // 주석 라인 출력 여부
  if (argc >= 4 && strcmp(argv[3], "--show-comments") == 0)
    show_comment_lines = true;

  // 1) inst.data 로드: 명령어 테이블 초기화
  load_inst_table(inst_path);

  // 2) 소스 파일 라인별 파싱: 각 라인을 token으로 변환
  FILE *fp = fopen(src_path, "r");
  if (!fp) {
    perror(src_path);
    return 1;
  }

  char line[MAX_LINE_LEN];
  int lineno = 0;
  while (fgets(line, sizeof(line), fp)) {
    lineno++;
    // 각 라인을 파싱하여 token 생성
    token *t = parse_line_to_token(line, lineno);
    if (token_count < MAX_LINES) {
      token_table[token_count++] = t;
    } else {
      fprintf(stderr, "token_table overflow at line %d\n", lineno);
      free(t);
      break;
    }
  }
  fclose(fp);

  // 3) 1패스: 위치 카운터 계산 및 심볼 테이블 생성
  // - START 지시어에서 시작 주소 읽기
  // - 각 명령어/지시어의 크기에 따라 위치 카운터 증가
  // - 레이블이 있으면 심볼 테이블에 추가
  pass1();

  // 4) 2패스: 오브젝트 코드 생성
  // - 각 토큰에 대해 명령어 정보를 찾아 오브젝트 코드 생성
  // - Format 1, 2, 3, 4 명령어 및 BYTE, WORD 지시어 처리
  pass2();

  // 5) 결과 출력: 테이블 형태로 출력
  print_header();
  for (int i = 0; i < token_count; i++) {
    token *t = token_table[i];
    const inst *info = NULL;
    if (t->operator) {
      // operator를 대문자로 변환하여 명령어 테이블에서 검색
      char key[64];
      strncpy(key, t->operator, sizeof(key) - 1);
      key[sizeof(key) - 1] = '\0';
      strtoupper(key);
      info = find_inst(key);
    }
    print_token_row(t, info, show_comment_lines);
  }

  // 6) 메모리 해제: 동적 할당된 메모리 해제
  for (int i = 0; i < token_count; i++) {
    token *t = token_table[i];
    if (t) {
      free(t->label);    // label 문자열 해제
      free(t->operator); // operator 문자열 해제
      free(t);           // token 구조체 해제
    }
  }

  return 0;
}

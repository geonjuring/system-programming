# SIC 어셈블러 소스코드

## 실행 방법
```bash
.\sic_parse.exe inst.data.txt 2-1.sic
```

---

## 헤더 및 상수 정의

```c
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 설정 상수
#define MAX_LINES 5000
#define MAX_OPERAND 3
#define MAX_INST 256
#define MAX_LINE_LEN 1024
#define MAX_SYMBOLS 1000
```

---

## 자료구조

### token_unit 구조체
어셈블리 라인을 파싱한 결과를 저장하는 토큰 구조체

```c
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
```

### symbol_entry 구조체
심볼 테이블 엔트리

```c
typedef struct symbol_entry {
  char name[64];
  unsigned int address;
} symbol_entry;
```

### inst_unit 구조체
명령어 정보를 저장하는 구조체

```c
typedef struct inst_unit {
  char str[16];     // mnemonic
  char cls[4];      // class(M, RR, R, RN, N, -, ...)
  int format;       // 0,1,2,3,4 등 (0은 directive 등)
  unsigned char op; // opcode(바이트)
  int ops;          // 예상 피연산자 개수(휴리스틱)
} inst;
```

---

## 전역 테이블

```c
static token *token_table[MAX_LINES];
static int token_count = 0;

static inst inst_table[MAX_INST];
static int inst_index = 0;

static symbol_entry symbol_table[MAX_SYMBOLS];
static int symbol_count = 0;

static unsigned int start_address = 0; // START 지시어의 시작 주소
```

---

## 유틸리티 함수

### 문자열 처리 함수

```c
// 문자열 복사 함수 (동적 할당)
static char *strdup2(const char *s);

// 문자열 오른쪽 공백 제거
static void rstrip(char *s);

// 문자열 왼쪽 공백 제거 (in-place)
static void lstrip_inplace(char **ps);

// 문자열 양쪽 공백 제거
static void trim(char *s);

// 문자열을 대문자로 변환
static void strtoupper(char *s);

// 탭 문자를 공백으로 변환
static void replace_tabs_with_space(char *s);

// 연속된 공백을 하나의 공백으로 축소
static void collapse_spaces(char *s);
```

### 파싱 헬퍼 함수

```c
// 라인에서 첫 번째 '.' 이후를 주석으로 분리
static char *split_trailing_comment(char *line, char *out_comment, size_t outsz);

// 피연산자 문자열을 콤마(,) 기준으로 분리
static int split_operands(char *rest, char out_ops[MAX_OPERAND][20]);
```

---

## inst.data 로더

### 주요 함수

```c
// 명령어 클래스와 포맷으로부터 예상 피연산자 개수 추론
static int infer_ops_from_cls(const char *mn, const char *cls, int format);

// inst.data 파일에서 명령어 테이블 로드
// 파일 형식: "MNEMONIC  CLASS  FORMAT  OPCHEX" (공백으로 구분)
static void load_inst_table(const char *path);

// 명령어 테이블에서 니모닉으로 명령어 정보 검색
static const inst *find_inst(const char *mnemonic);
```

**infer_ops_from_cls 규칙:**
- `RR`: 2개 (예: COMPR r1,r2)
- `RN`: 2개 (예: SHIFTL r1,n)
- `R`: 1개 (예: CLEAR r)
- `N`: 1개 (예: SVC n)
- `M`: 1개
- Format 1의 `-` 클래스: 0개 (FIX/FLOAT/NORM 등)
- RSUB: 0개

---

## 심볼 테이블 관리

```c
// 심볼 테이블에 레이블 추가 (중복 체크)
static void add_symbol(const char *name, unsigned int address);

// 심볼 테이블에서 레이블 이름으로 주소 검색
static unsigned int find_symbol(const char *name);
```

---

## 위치 카운터 계산 (1패스)

### 주요 함수

```c
// 명령어 또는 지시어의 메모리 크기 계산
static unsigned int calculate_format_size(const inst *info, const token *t);
```

**크기 계산 규칙:**
- Format 1: 1바이트
- Format 2: 2바이트
- Format 3: 3바이트
- Format 4: 4바이트
- BYTE: C'...'는 문자열 길이, X'...'는 헥스 바이트 수
- WORD: 3바이트
- RESB: 피연산자 값만큼 바이트
- RESW: 피연산자 값 * 3 바이트

### 1패스 동작

```c
static void pass1(void);
```

**동작:**
1. START 지시어에서 시작 주소 읽기
2. 각 명령어/지시어의 크기에 따라 위치 카운터 증가
3. 레이블이 있으면 심볼 테이블에 추가
4. 첫 번째 END 지시어는 출력하지 않음 (주석 라인으로 표시)

**특별 처리:**
- "COPY START 1000" 형태에서 "COPY"가 operator로 파싱된 경우 재처리
- END 지시어 이후는 주소 계산하지 않음
- 명령어가 아닌 라인은 주석으로 처리

---

## 오브젝트 코드 생성 (2패스)

### 주요 함수

```c
// 피연산자 문자열을 숫자 값으로 변환
static unsigned int parse_operand_value(const char *opnd);
```

**변환 규칙:**
- X'...' 형태: 16진수 값
- 심볼 이름: 심볼 테이블에서 주소 조회
- 숫자: 16진수 또는 10진수로 해석

### 오브젝트 코드 생성

```c
static unsigned int generate_object_code(const token *t, const inst *info, unsigned int pc);
```

**Format별 처리:**

**Format 1 (1바이트):**
```c
return opcode;
```

**Format 2 (2바이트):**
- 레지스터-레지스터 명령어 (예: COMPR, ADDR)
- 오브젝트 코드: `[opcode(8bit)][r1(4bit)][r2(4bit)]`
- 레지스터: A(0), X(1), L(2), B(3), S(4), T(5), F(6)

**Format 3 (3바이트):**
- 메모리 참조 명령어의 표준 포맷 (예: LDA, STA, JSUB)
- 오브젝트 코드: `[opcode(6bit)][n][i][x][b][p][e][disp(12bit)]`
- PC 상대 주소(displacement) 계산: -2048 ~ 2047 범위
- 인덱스 주소 지정: `,X` 형태 (예: "BUFFER,X")
- n=0, i=1, x=indexed, b=0, p=1, e=0

**Format 4 (4바이트):**
- 확장 포맷, 20비트 절대 주소 사용
- 오브젝트 코드: `[opcode(6bit)][n][i][x][b][p][e][주소(20bit)]`
- n=0, i=1, x=0, b=0, p=0, e=1

**지시어:**
- BYTE: C'...' 또는 X'...' 또는 숫자
- WORD: 3바이트 워드 값

### 2패스 동작

```c
static void pass2(void);
```

각 토큰에 대해 명령어 정보를 찾아 오브젝트 코드 생성

---

## 입력 소스 파싱

### 주요 함수

```c
// 문자열이 공백만 있는지 확인
static bool is_blank_or_only_spaces(const char *s);

// 어셈블리 소스 라인을 파싱하여 토큰으로 변환
static token *parse_line_to_token(char *raw, int lineno);
```

**파싱 규칙:**
- 라인 선두가 '.'이면 전체 주석 라인
- 라인 선두 공백이 있으면 label 없음, 아니면 첫 토큰이 label
- "COPY START 1000" 형태는 특별 처리 (COPY는 label, START는 operator)
- 피연산자는 콤마(,)로 구분하여 최대 MAX_OPERAND개까지

**처리 단계:**
1. 탭을 공백으로 변환
2. 오른쪽 공백 제거
3. 빈 줄 확인
4. '.'으로 시작하는 주석 라인 확인
5. trailing comment 분리 ('.' 이후)
6. label 유무 판정 (선두 공백 여부)
7. operator 및 operand 추출

---

## 출력

### 주요 함수

```c
// 출력 테이블 헤더 출력
static void print_header(void);

// 토큰 정보를 한 행으로 출력
static void print_token_row(const token *t, const inst *info, bool show_comment_lines);
```

**출력 형식:**
```
Line# | Address | Label | Operator | Operand | Object Code
```

**출력 규칙:**
- 주석 라인은 `show_comment_lines`가 false면 출력하지 않음
- END 지시어는 주소를 출력하지 않음
- Format에 따라 오브젝트 코드 형식 변경 (1바이트~4바이트)
- BYTE: C'...'는 16진수로 변환, X'...'는 그대로 출력
- WORD: 6자리 16진수로 출력

---

## 메인 함수

```c
int main(int argc, char **argv);
```

### 프로그램 실행 흐름

1. **명령행 인자 파싱 및 검증**
   - `argv[1]`: inst.data 파일 경로
   - `argv[2]`: SIC 어셈블리 소스 파일 경로
   - `argv[3]`: (선택) "--show-comments" - 주석 라인도 출력

2. **inst.data 파일 로드 (OPCODE 테이블)**
   ```c
   load_inst_table(inst_path);
   ```

3. **소스 파일 라인별 파싱 (token 생성)**
   ```c
   token *t = parse_line_to_token(line, lineno);
   token_table[token_count++] = t;
   ```

4. **1패스: 위치 카운터 계산 및 심볼 테이블 생성**
   ```c
   pass1();
   ```

5. **2패스: 오브젝트 코드 생성**
   ```c
   pass2();
   ```

6. **결과 출력 (테이블 형태)**
   ```c
   print_header();
   for (int i = 0; i < token_count; i++) {
     print_token_row(token_table[i], info, show_comment_lines);
   }
   ```

7. **메모리 해제**
   ```c
   free(t->label);
   free(t->operator);
   free(t);
   ```

---

## 주요 기능 요약

### 지원하는 명령어 포맷
- Format 1: 1바이트 (opcode만)
- Format 2: 2바이트 (레지스터-레지스터)
- Format 3: 3바이트 (PC 상대 주소)
- Format 4: 4바이트 (확장 포맷)

### 지원하는 지시어
- START: 프로그램 시작 주소
- END: 프로그램 종료
- BYTE: 바이트 데이터 (C'...', X'...', 숫자)
- WORD: 워드 데이터
- RESB: 바이트 예약
- RESW: 워드 예약
- EQU: 등가 정의

### 주요 특징
- 2패스 어셈블러 (1패스: 주소 계산, 2패스: 오브젝트 코드 생성)
- 심볼 테이블 관리 (레이블 주소 해결)
- PC 상대 주소 지원 (Format 3)
- 인덱스 주소 지정 지원 (',X')
- 주석 처리 ('.'으로 시작하거나 trailing comment)


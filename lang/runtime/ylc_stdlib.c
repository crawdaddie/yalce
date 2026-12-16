#include "ylc_stdlib.h"
#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <json-c/json.h>
#include <json-c/linkhash.h>

static const uint32_t YLC_RC_HEAP_COUNT = 1;
static const uint32_t YLC_RC_DEFAULT_TAG = 0;
static const size_t CSTR_NUL_BYTES = 1;

void str_copy(char *dest, char *src, int len) {
  // printf("calling str copy %s %s %d\n", dest, src, len);
  memcpy(dest, src, len);
  dest[len + 1] = '\0';
}

void print(_String str) { printf("%s", str.chars); }
void printc(char c) { printf("%c", c); }

static YlcRcHeader *__ylc_header(void *payload) {
  return (YlcRcHeader *)((char *)payload - sizeof(YlcRcHeader));
}

void __ylc_dup(void *ptr) {
  if (!ptr) {
    return;
  }
  YlcRcHeader *header = __ylc_header(ptr);
  if (header->rc == 0) {
    return;
  }
  header->rc += 1;
}

void __ylc_drop(void *ptr) {
  if (!ptr) {
    return;
  }
  YlcRcHeader *header = __ylc_header(ptr);
  if (header->rc == 0) {
    return;
  }
  header->rc -= 1;
  if (header->rc == 0) {
    free(header);
  }
}

void fprint(FILE *f, _String str) { fprintf(f, "%s", str.chars); }

static void *ylc_rc_alloc(size_t payload_size) {
  YlcRcHeader *header = malloc(sizeof(YlcRcHeader) + payload_size);
  if (header == NULL) {
    return NULL;
  }

  header->rc = YLC_RC_HEAP_COUNT;
  header->tag_or_size_class = YLC_RC_DEFAULT_TAG;

  return (char *)header + sizeof(YlcRcHeader);
}

char *ylc_string_alloc(int32_t size) {
  if (size < 0) {
    return NULL;
  }

  return ylc_rc_alloc((size_t)size);
}

typedef struct lh_table *(*JsonGetObjectFn)(const struct json_object *object);

static struct lh_table *json_table(void *object) {
  static JsonGetObjectFn get_object;
  static bool looked_up;

  if (!looked_up) {
    get_object = (JsonGetObjectFn)dlsym(RTLD_DEFAULT, "json_object_get_object");
    looked_up = true;
  }

  if (!get_object || !object) {
    return NULL;
  }

  return get_object((struct json_object *)object);
}

int32_t json_object_length(void *object) {
  struct lh_table *table = json_table(object);
  return table ? (int32_t)table->count : 0;
}

static struct lh_entry *json_entry_at(void *object, int32_t index) {
  struct lh_table *table = json_table(object);
  if (!table || index < 0 || index >= (int32_t)table->count) {
    return NULL;
  }

  struct lh_entry *entry = table->head;
  for (int32_t i = 0; entry && i < index; i++) {
    entry = entry->next;
  }

  return entry;
}

const char *json_object_key_at(void *object, int32_t index) {
  struct lh_entry *entry = json_entry_at(object, index);
  return entry ? (const char *)entry->k : NULL;
}

void *json_object_value_at(void *object, int32_t index) {
  struct lh_entry *entry = json_entry_at(object, index);
  return entry ? (void *)entry->v : NULL;
}

static void ylc_rc_free(void *payload) {
  if (payload == NULL) {
    return;
  }

  free(__ylc_header(payload));
}

static _String alloc_string(const char *chars, size_t len) {
  char *payload = ylc_rc_alloc(len + CSTR_NUL_BYTES);
  if (payload == NULL) {
    return (_String){0, 0, NULL};
  }

  memcpy(payload, chars, len);
  payload[len] = '\0';

  return (_String){(int32_t)len, 0, payload};
}

static int script_argc;
static char **script_argv;

void ylc_set_args(int count, char **args) {
  script_argc = count;
  script_argv = args;
}

int ylc_argc(void) { return script_argc; }

_String ylc_argv(int index) {
  const char *arg = index >= 0 && index < script_argc ? script_argv[index] : "";
  return alloc_string(arg, strlen(arg));
}

// The array and its strings can be dropped independently of process argv.
_StringArray ylc_args(void) {
  _String *args = ylc_rc_alloc(sizeof(*args) * script_argc);
  if (!args) {
    return (_StringArray){0};
  }
  for (int i = 0; i < script_argc; i++) {
    args[i] = ylc_argv(i);
    if (!args[i].chars) {
      for (int j = 0; j < i; j++) {
        __ylc_drop((void *)args[j].chars);
      }
      __ylc_drop(args);
      return (_StringArray){0};
    }
  }
  return (_StringArray){script_argc, 0, args};
}

static STRLIST *alloc_str_node(_String str) {
  STRLIST *node = ylc_rc_alloc(sizeof(STRLIST));
  if (node == NULL) {
    return NULL;
  }

  node->data = str;
  node->next = NULL;

  return node;
}

static void free_lines(STRLIST *list) {
  while (list != NULL) {
    STRLIST *next = (STRLIST *)list->next;
    ylc_rc_free((void *)list->data.chars);
    ylc_rc_free(list);
    list = next;
  }
}

struct char_matrix {
  int32_t rows;
  int32_t cols;
  _String data;
};

void print_char_matrix(int32_t m, int32_t n, char *A) {

  for (int row = 0; row < m; row++) {
    for (int col = 0; col < n; col++) {
      printf("%c", A[row * m + col]);
    }
    printf("\n");
  }
}

// uniformly distributed integer between 0 and range-1
int rand_int(int range) {
  int rand_int = rand();
  double rand_double = (double)rand_int / RAND_MAX;
  rand_double = rand_double * range;
  return (int)rand_double;
}

// uniformly distributed double between 0 and 1.0
double rand_double() {
  int rand_int = rand();
  double rand_double = (double)rand_int / RAND_MAX;
  // rand_double = rand_double * 2 - 1;
  return rand_double;
}

// uniformly distributed double between min and max
double rand_double_range(double min, double max) {
  int rand_int = rand();
  double rand_double = (double)rand_int / RAND_MAX;
  rand_double = rand_double * (max - min) + min;
  return rand_double;
}

void *ylc_alloc_zeroed_state(int32_t n_bytes) {
  return calloc(1, (size_t)n_bytes);
}

double amp_db(double amplitude) { return 20.0f * log10(amplitude); }
double db_amp(double db) { return pow(10.0f, db / 20.0f); }

double semitone_to_rate(double i) { return pow(2.0, i / 12.0f); }

// bipolar input is in the range [-1, 1]
double bipolar_scale(double min, double max, double bipolar_input) {
  return min + (max - min) * (0.5 + (bipolar_input * 0.5));
}
// unipolar input is in the range [0, 1]
double unipolar_scale(double min, double max, double unipolar_input) {
  return min + (max - min) * (unipolar_input);
}

FILE *get_stderr() { return stderr; }
FILE *get_stdout() { return stdout; }

_String string_concat(_String *strings, int num_strings) {
  int total_len = 0;
  int lengths[num_strings];

  for (int i = 0; i < num_strings; i++) {
    lengths[i] = strings[i].size;
    total_len += lengths[i];
  }

  char *concatted = ylc_rc_alloc((size_t)total_len + CSTR_NUL_BYTES);
  if (concatted == NULL) {
    return (_String){0, 0, NULL};
  }

  int offset = 0;
  for (int i = 0; i < num_strings; i++) {
    strncpy(concatted + offset, strings[i].chars, lengths[i]);
    offset += lengths[i];
  }

  concatted[total_len] = '\0';

  return (_String){total_len, 0, concatted};
}

_String string_add(_String a, _String b) {
  return string_concat((_String[]){a, b}, 2);
}

char *cstr(_String s) { return s.chars; }
_String from_cstr(int len, char *s) { return (_String){len, 0, s}; }

char char_of_int(int c) { return (char)c; }
int int_of_char(char c) { return (int)c; }
int char_to_hex_int(char c) {
  // Convert the character to lowercase for easier processing
  c = tolower(c);

  if (c >= '0' && c <= '9') {
    return c - '0';
  } else if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  } else {
    // Return -1 or another error indicator for invalid input
    return -1;
  }
}

_String transpose_string(int input_rows, int input_cols, int output_rows,
                         int output_cols, _String input) {
  char *transposed =
      malloc(sizeof(char) * ((output_rows * (output_cols + 1)) + 1));

  memset(transposed, '\n', output_rows * (output_cols + 1));

  int output_idx;
  for (int i = 0; i < input_rows; i++) {
    for (int j = 0; j < input_cols; j++) {
      int input_idx = (input_cols + 1) * i + j;
      char c = input.chars[input_idx];
      output_idx = (output_cols + 1) * j + i;
      transposed[output_idx] = c;
    }
  }
  transposed[output_idx + 1] = '\0';
  _String result = {output_idx, 0, transposed};
  return result;
}

ByteArray read_bytes(FILE *f) {
  ByteArray result = {0, 0, NULL};

  long original_pos = ftell(f);
  if (original_pos == -1) {
    perror("Error getting current file position");
    return result;
  }

  if (fseek(f, 0, SEEK_END) != 0) {
    perror("Error seeking to end of file");
    return result;
  }

  long file_size = ftell(f);
  if (file_size == -1) {
    perror("Error getting file size");
    return result;
  }

  if (file_size > INT32_MAX) {
    fprintf(stderr, "Error: file too large\n");
    return result;
  }

  if (fseek(f, 0, SEEK_SET) != 0) {
    perror("Error seeking to beginning of file");
    return result;
  }

  // Return a normal YLC string so RC dup/drop can touch it.
  char *bytes = ylc_rc_alloc((size_t)file_size + CSTR_NUL_BYTES);
  if (bytes == NULL) {
    perror("Memory allocation failed");
    return result;
  }

  size_t bytes_read = fread(bytes, 1, file_size, f);
  if (bytes_read < file_size && !feof(f)) {
    perror("Error reading file");
    ylc_rc_free(bytes);
    return result;
  }

  bytes[bytes_read] = '\0';
  result.size = (int32_t)bytes_read;
  result.offset = 0;
  result.chars = bytes;

  if (fseek(f, original_pos, SEEK_SET) != 0) {
    perror("Error restoring file position");
  }

  return result;
}

/*
 * Free the memory used by a _YLC__String_List
 */
void free_str_list(_YLC__String_List *list) {
  while (list != NULL) {
    _YLC__String_List *next = list->next;
    // Note: We don't free data.chars because it points into the original buffer
    free(list);
    list = next;
  }
}

ReadLinesResult read_lines(FILE *f) {
  if (f == NULL) {
    fprintf(stderr, "Error: NULL file pointer\n");
    return (ReadLinesResult){NULL, 0};
  }

  ByteArray file_bytes = read_bytes(f);
  if (file_bytes.chars == NULL || file_bytes.size == 0) {
    ylc_rc_free((void *)file_bytes.chars);
    return (ReadLinesResult){NULL, 0};
  }

  STRLIST *head = NULL;
  STRLIST *tail = NULL;
  char *buffer = (char *)file_bytes.chars;
  char *line_start = buffer;
  size_t line_length = 0;

  int num_lines = 0;
  for (size_t i = 0; i < file_bytes.size; i++) {
    if (buffer[i] == '\n' || i == file_bytes.size - 1) {
      if (i == file_bytes.size - 1 && buffer[i] != '\n') {
        line_length++;
      }

      // Lines are normal YLC strings so RC dup/drop can touch them.
      _String line = alloc_string(line_start, line_length);
      if (line.chars == NULL) {
        ylc_rc_free((void *)file_bytes.chars);
        free_lines(head);
        return (ReadLinesResult){NULL, 0};
      }

      STRLIST *node = alloc_str_node(line);
      if (node == NULL) {
        ylc_rc_free((void *)line.chars);
        ylc_rc_free((void *)file_bytes.chars);
        free_lines(head);
        return (ReadLinesResult){NULL, 0};
      }

      if (head == NULL) {
        head = node;
      } else {
        tail->next = (struct _YLC__String_List *)node;
      }
      tail = node;

      line_start = buffer + i + 1;
      line_length = 0;
      num_lines++;
    } else {
      line_length++;
    }
  }

  ylc_rc_free((void *)file_bytes.chars);

  return (ReadLinesResult){head, num_lines};
}

struct _OptFile open_file(_String path, _String mode) {
  const char *filename = path.chars;

  if (*filename == '~') {
    char *HOME = getenv("HOME");
    if (!HOME) {
      fprintf(stderr, "could not resolve ~");
      return (struct _OptFile){1, NULL};
    }

    char *mem = calloc(strlen(HOME) + strlen(filename), sizeof(char));
    sprintf(mem, "%s%s", HOME, filename + 1);
    filename = mem;
  }

  FILE *f = fopen(filename, mode.chars);
  if (f) {
    return (struct _OptFile){0, f};
  }
  return (struct _OptFile){1, NULL};
}

struct sockaddr *create_server_addr(int af_inet, int inaddr_any, int port) {

  struct sockaddr_in *_server_addr = malloc(sizeof(struct sockaddr_in));

  struct sockaddr_in servaddr = {};

  // assign IP, PORT
  servaddr.sin_family = af_inet;
  servaddr.sin_addr.s_addr = htonl(inaddr_any);
  servaddr.sin_port = htons(port);
  *_server_addr = servaddr;
  return (struct sockaddr *)_server_addr;
}

double relu_d(double i) { return i < 0. ? 0. : i; }

void scanf_item(const char *fmt_string, const char *input_string, void *val) {
  // printf("scanf item %s '%s'\n", fmt_string, input_string);
  sscanf(input_string, fmt_string, val);
}

void scanf_df(const char *fmt_string, const char *input_string, int size,
              void **pointers) {
  // The correct order of parameters for sscanf is:
  // sscanf(input_string, fmt_string, arg1, arg2, ...)

  // We have pointers[0], pointers[1], etc. but sscanf needs them as separate
  // arguments Unfortunately, there's no standard way in C to convert an array
  // of pointers to varargs

  // We'll use a switch statement based on 'size' to handle a fixed number of
  // cases
  switch (size) {
  case 0:
    // No arguments to parse
    break;
  case 1:
    sscanf(input_string, fmt_string, pointers[0]);
    break;
  case 2:
    sscanf(input_string, fmt_string, pointers[0], pointers[1]);
    break;
  case 3:
    sscanf(input_string, fmt_string, pointers[0], pointers[1], pointers[2]);
    break;
  case 4:
    sscanf(input_string, fmt_string, pointers[0], pointers[1], pointers[2],
           pointers[3]);
    break;
  case 5:
    sscanf(input_string, fmt_string, pointers[0], pointers[1], pointers[2],
           pointers[3], pointers[4]);
    break;
  case 6:
    sscanf(input_string, fmt_string, pointers[0], pointers[1], pointers[2],
           pointers[3], pointers[4], pointers[5]);
    break;
  case 7:
    sscanf(input_string, fmt_string, pointers[0], pointers[1], pointers[2],
           pointers[3], pointers[4], pointers[5], pointers[6]);
    break;
  case 8:
    sscanf(input_string, fmt_string, pointers[0], pointers[1], pointers[2],
           pointers[3], pointers[4], pointers[5], pointers[6], pointers[7]);
    break;
  default:
    fprintf(stderr, "Error: _scanf supports max 8 arguments\n");
    break;
  }
}
// Correctly defined _matrix_vec_mul implementation
void _matrix_vec_mul(int rows, int cols, double *matrix_data,
                     double *vector_data) {
  // Create a temporary array to store results
  double temp[rows];
  for (int i = 0; i < rows; i++) {
    temp[i] = 0.0;
    for (int j = 0; j < cols; j++) {
      temp[i] += matrix_data[i * cols + j] * vector_data[j];
    }
  }

  // Copy results back to the vector
  for (int i = 0; i < rows; i++) {
    vector_data[i] = temp[i];
  }
}

// Correctly defined _matrix_vec_mul implementation
_DoubleArray matrix_vec_mul_double(int rows, int cols, _DoubleArray matrix,
                                   _DoubleArray vec, _DoubleArray out) {
  double *matrix_data = matrix.data;
  double *vector_data = vec.data;
  double *temp = out.data;
  // Create a temporary array to store results
  for (int i = 0; i < rows; i++) {
    temp[i] = 0.0;
    for (int j = 0; j < cols; j++) {
      temp[i] += matrix_data[i * cols + j] * vector_data[j];
    }
  }

  // Copy results back to the vector
  for (int i = 0; i < rows; i++) {
    temp[i] = temp[i];
  }

  return out;
}

double vec_dot_double(_DoubleArray a, _DoubleArray b) {
  double *matrix_data = a.data;
  double *vector_data = b.data;
  double out = 0.0;
  // Create a temporary array to store results
  for (int i = 0; i < a.size; i++) {
    out += matrix_data[i] * vector_data[i];
  }

  return out;
}

// Define vec_add to properly add vectors
void _vec_add(int size, double *vec1, double *vec2) {
  for (int i = 0; i < size; i++) {
    vec2[i] += vec1[i];
  }
}

void _arr_copy(int size, double *from, double *to) {
  int idx = 0;
  while (size--) {
    // printf("%d to %d\n", idx, idx);
    *to = *from;
    to++;
    from++;
    idx++;
  }
}

double *mmap_double_array(int32_t data_size, double *data,
                          const char *filename) {

  struct stat file_stat;
  int file_exists = (stat(filename, &file_stat) == 0);

  if (!file_exists) {
    int fd = open(filename, O_RDWR | O_CREAT, (mode_t)0600);
    if (fd == -1) {
      printf("%s: \n", filename);
      perror("Error opening file for writing");
      return NULL;
    }

    if (write(fd, data, data_size * sizeof(double)) !=
        data_size * sizeof(double)) {

      printf("%s: \n", filename);
      perror("Error writing data to file");
      close(fd);
      return NULL;
    }

    close(fd);
  }

  int fd = open(filename, O_RDWR, (mode_t)0600);
  if (fd == -1) {

    printf("%s: \n", filename);
    perror("Error opening file for mapping");
    return NULL;
  }

  struct stat sb;
  if (fstat(fd, &sb) == -1) {
    perror("Error getting file size");
    close(fd);
    return NULL;
  }

  double *mapped_data = (double *)mmap(NULL, sb.st_size, PROT_READ | PROT_WRITE,
                                       MAP_SHARED, fd, 0);
  if (mapped_data == MAP_FAILED) {
    perror("Error mmapping the file");
    close(fd);
    return NULL;
  }

  close(fd);
  free(data);

  return mapped_data;
}

ByteArray mmap_bytes(const char *filename) {
  const int32_t max_mapped_bytes = INT32_MAX;
  char *expanded = NULL;
  const char *path = filename;

  if (filename && filename[0] == '~') {
    const char *home = getenv("HOME");
    if (!home) {
      return (ByteArray){0, 0, NULL};
    }

    size_t path_size = strlen(home) + strlen(filename);
    expanded = malloc(path_size);
    if (!expanded) {
      return (ByteArray){0, 0, NULL};
    }

    snprintf(expanded, path_size, "%s%s", home, filename + 1);
    path = expanded;
  }

  struct stat file_stat;
  if (stat(path, &file_stat) != 0 || file_stat.st_size > max_mapped_bytes) {
    free(expanded);
    return (ByteArray){0, 0, NULL};
  }

  int fd = open(path, O_RDONLY);
  free(expanded);
  if (fd == -1) {
    return (ByteArray){0, 0, NULL};
  }

  void *mapped = mmap(NULL, (size_t)file_stat.st_size, PROT_READ, MAP_PRIVATE,
                      fd, 0);
  close(fd);

  if (mapped == MAP_FAILED) {
    return (ByteArray){0, 0, NULL};
  }

  return (ByteArray){(int32_t)file_stat.st_size, 0, mapped};
}

ByteArray byte_slice(ByteArray bytes, int32_t offset, int32_t size) {
  if (!bytes.chars || offset < 0 || size < 0 || offset > bytes.size ||
      size > bytes.size - offset) {
    return (ByteArray){0, 0, NULL};
  }

  return (ByteArray){size, 0, bytes.chars + offset};
}

void munmap_bytes(ByteArray bytes) {
  if (bytes.chars && bytes.size > 0) {
    munmap((void *)bytes.chars, (size_t)bytes.size);
  }
}

void *mmap_file(const char *filename) {
  ByteArray bytes = mmap_bytes(filename);
  return (void *)bytes.chars;
}

int32_t mmap_file_size(const char *filename) {
  char *expanded = NULL;
  const char *path = filename;

  if (filename && filename[0] == '~') {
    const char *home = getenv("HOME");
    if (!home) {
      return 0;
    }

    size_t path_size = strlen(home) + strlen(filename);
    expanded = malloc(path_size);
    if (!expanded) {
      return 0;
    }

    snprintf(expanded, path_size, "%s%s", home, filename + 1);
    path = expanded;
  }

  struct stat file_stat;
  int result = stat(path, &file_stat) == 0 && file_stat.st_size <= INT32_MAX
                   ? (int32_t)file_stat.st_size
                   : 0;
  free(expanded);
  return result;
}

ByteArray mmap_file_read(void *mapping, int32_t offset, int32_t size) {
  if (!mapping || offset < 0 || size < 0) {
    return (ByteArray){0, 0, NULL};
  }

  return alloc_string((const char *)mapping + offset, (size_t)size);
}

void *mmap_file_ptr(void *mapping, int32_t offset) {
  if (!mapping || offset < 0) {
    return NULL;
  }

  return (char *)mapping + offset;
}

void munmap_file(void *mapping, int32_t size) {
  if (mapping && size > 0) {
    munmap(mapping, (size_t)size);
  }
}

_DoubleArray double_array_from_raw(int32_t size, double *data) {
  return (_DoubleArray){size, 0, data};
}

void mmap_sync_array(int32_t size, double *data) {
  msync(data, size, MS_ASYNC);
}

int char_to_int(char c) { return (int)c; }

int _multinomial(int size, double *weights) {
  double randd = rand_double();
  double cum = 0.;
  for (int i = 0; i < size; i++) {
    cum += weights[i];
    if (randd <= cum) {
      return i;
    }
  }
  return size - 1;
}

static const double two_pi = 2.0 * M_PI;

double nonzero_randu_double() {
  double u1;
  do {
    u1 = rand_double();
  } while (u1 == 0.);
  return u1;
}

DoublePair _randn_pair(double mu, double sigma) {
  // create two random numbers, make sure u1 is greater than zero
  double u1, u2;
  u1 = nonzero_randu_double();
  u2 = rand_double();

  // compute z0 and z1
  double mag = sigma * sqrt(-2.0 * log(u1));
  double z0 = mag * cos(two_pi * u2) + mu;
  double z1 = mag * sin(two_pi * u2) + mu;

  return (DoublePair){z0, z1};
}

double double_from_bytes(char *bytes) { return *(double *)bytes; }

typedef struct {
  double value;
  int chars_consumed;
} ParseDoubleResult;

// Simple version using strtod (recommended)
void parse_double_simple(const char *str, double *d, int *cons) {
  ParseDoubleResult result = {0.0, 0};

  if (!str) {
    return;
  }

  char *endptr;

  double value = strtod(str, &endptr);

  if (endptr == str) {
    return;
  }

  *d = value;
  *cons = (int)(endptr - str);

  return;
}

int first_str_match(const char *str, const char *delim) {
  int i = 0;
  int delim_len = strlen(delim);
  while (*str != '\0') {
    if (strncmp(str, delim, delim_len) == 0) {
      return i;
    }
    i++;
    str++;
  }
  return -1;
}

STRLIST *string_split(_String str, _String delim) {

  if (str.size == 0) {
    return NULL;
  }

  STRLIST *head = NULL;
  STRLIST *tail = NULL;

  int start = 0;
  int i = 0;

  while (i <= str.size - delim.size) {
    if (strncmp(str.chars + i, delim.chars, delim.size) == 0) {
      STRLIST *new_node = malloc(sizeof(STRLIST));
      new_node->data.size = i - start;
      new_node->data.offset = 0;
      new_node->data.chars = str.chars + start;
      new_node->next = NULL;

      if (head == NULL) {
        head = tail = new_node;
      } else {
        tail->next = new_node;
        tail = new_node;
      }

      i += delim.size;
      start = i;
    } else {
      i++;
    }
  }

  STRLIST *new_node = malloc(sizeof(STRLIST));
  new_node->data.size = str.size - start;
  new_node->data.offset = 0;
  new_node->data.chars = str.chars + start;
  new_node->next = NULL;

  if (head == NULL) {
    head = tail = new_node;
  } else {
    tail->next = new_node;
    tail = new_node;
  }

  return head;
}

int parse_num(const char *str) {

  if (str == NULL || *str == '\0') {
    return -1;
  }

  int count = 0;
  int i = 0;

  // Handle optional leading sign
  if (str[i] == '+' || str[i] == '-') {
    i++;
    count++;
  }

  // Check if we have at least one digit after optional sign
  if (str[i] < '0' || str[i] > '9') {
    return -1;
  }

  // Count integer part digits
  while (str[i] >= '0' && str[i] <= '9') {
    i++;
    count++;
  }

  // Check for decimal point and fractional part
  if (str[i] == '.') {
    i++;
    count++;

    // Count fractional digits (at least one digit required after decimal point)
    if (str[i] < '0' || str[i] > '9') {
      // No digits after decimal point, backtrack
      count--;
    } else {
      while (str[i] >= '0' && str[i] <= '9') {
        i++;
        count++;
      }
    }
  }

  return count;
}

_String cstr_to_str(char *chars) {
  return (_String){.size = strlen(chars), .offset = 0, .chars = chars};
}

int set_env(_String varname, _String val) {
  return setenv(varname.chars, val.chars, 1);
}

int32_t int32_parse(_String str) {
  // char copy[str.size + 1];
  // copy[str.size] = '\0';
  // memcpy(copy, str.chars, str.size);
  int32_t x = (int32_t)strtol(str.chars, NULL, 10);
  return x;
}

int32_t parse_int(_String str) {
  // char copy[str.size + 1];
  // copy[str.size] = '\0';
  // memcpy(copy, str.chars, str.size);
  int32_t x = (int32_t)strtol(str.chars, NULL, 10);
  return x;
}

uint64_t parse_uint64(_String str) {
  // char copy[str.size + 1];
  // copy[str.size] = '\0';
  // memcpy(copy, str.chars, str.size);
  uint64_t x = (uint64_t)strtoll(str.chars, NULL, 10);
  return x;
}

double parse_double(_String str) {
  int len = str.size;
  char *copy[len + 1]; // copy input to ensure it's nul-terminated
  memcpy(copy, str.chars, len);
  return strtod(copy, NULL);
}

// Find first regex match in a string
// Returns 0 on success, 1 on failure or error
// res[0] will contain rm_so, res[1] will contain rm_eo on success
int regex_find_one(char *str, char *pattern, int32_t *res) {
  regex_t regex;
  regmatch_t match;

  int comp_result = regcomp(&regex, pattern, REG_EXTENDED);
  if (comp_result != 0) {
    return 1; // Compilation failed
  }

  int exec_result = regexec(&regex, str, 1, &match, 0);

  regfree(&regex);

  if (exec_result == 0) {
    res[0] = (int32_t)match.rm_so;
    res[1] = (int32_t)match.rm_eo;
    return 0; // Success
  } else {
    return 1; // Failure
  }
}

int32_t rshift(int32_t x, int32_t n) { return x >> n; }
int32_t lshift(int32_t x, int32_t n) { return x << n; }
int32_t bit_and(int32_t x, int32_t y) { return x & y; }
uint64_t u64_bit_and(uint64_t x, uint64_t y) { return x & y; }
uint64_t u64_bit_xor(uint64_t x, uint64_t y) { return x ^ y; }
int32_t u64_to_int(uint64_t x) { return (uint32_t)x; }
uint64_t char_to_uint64(char c) { return (uint64_t)(unsigned char)c; }

// Convert a byte to a 2-character hex string (e.g., 255 -> "ff", 16 -> "10")
_String char_to_hex_string(char byte) {
  static const char hex_chars[] = "0123456789abcdef";

  char *result = malloc(3); // 2 hex chars + null terminator
  if (!result) {
    return (_String){.size = 0, .offset = 0, .chars = NULL};
  }

  unsigned char ubyte =
      (unsigned char)byte; // Treat as unsigned for correct hex conversion
  result[0] = hex_chars[(ubyte >> 4) & 0x0F]; // High nibble
  result[1] = hex_chars[ubyte & 0x0F];        // Low nibble
  result[2] = '\0';

  return (_String){.size = 2, .offset = 0, .chars = result};
}
int ilog2(long long x) { return 64 - __builtin_clzl(x) - 1; }

long long u64pow(long long x, long long ex) {
  long long res = 1;
  while (ex--) {
    res = res * x;
  }
  return res;
}

int ipow(int base, int exp) {

  // Source - https://stackoverflow.com/a/101613
  // Posted by Elias Yarrkov, modified by community. See post 'Timeline' for
  // change history Retrieved 2026-06-06, License - CC BY-SA 3.0
  int result = 1;
  for (;;) {
    if (exp & 1)
      result *= base;
    exp >>= 1;
    if (!exp)
      break;
    base *= base;
  }

  return result;
}

int MAX_INT() { return INT_MAX; }

static int64_t int64_bits(uint64_t x) { return (int64_t)x; }

uint64_t int64_from_int(int32_t x) { return (uint64_t)(int64_t)x; }

uint64_t int64_from_uint64(uint64_t x) { return x; }

int32_t int64_to_int(uint64_t x) { return (int32_t)int64_bits(x); }

_String int64_str(uint64_t x) {
  char buf[32];
  int len = snprintf(buf, sizeof(buf), "%lld", (long long)int64_bits(x));

  if (len < 0) {
    return alloc_string("", 0);
  }

  return alloc_string(buf, (size_t)len);
}

uint64_t int64_add(uint64_t x, uint64_t y) { return x + y; }

uint64_t int64_mul(uint64_t x, uint64_t y) { return x * y; }

bool int64_eq(uint64_t x, uint64_t y) { return int64_bits(x) == int64_bits(y); }

bool int64_ne(uint64_t x, uint64_t y) { return int64_bits(x) != int64_bits(y); }

bool int64_lt(uint64_t x, uint64_t y) { return int64_bits(x) < int64_bits(y); }

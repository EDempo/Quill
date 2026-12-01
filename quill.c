/*
 * Quill - a small terminal text editor written in C.
 *
 * Quill is intentionally dependency-free: terminal handling uses termios,
 * rendering uses ANSI escape sequences, and file I/O uses POSIX calls.
 * The whole editor lives in one translation unit so it can be read from
 * top to bottom.
 *
 * Build and usage instructions live in README.md.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define QUILL_VERSION "1.0"
#define TAB_STOP 8
#define STATUS_MSG_LEN 80
#define CTRL_KEY(k) ((int)((unsigned int)(k) & 0x1fU))

/* Input modes. */
enum editor_mode { MODE_NORMAL = 'n', MODE_INSERT = 'i' };

/* Key values that fall outside the byte range. */
enum editor_key {
  ARROW_LEFT = -3,
  ARROW_RIGHT,
  ARROW_UP,
  ARROW_DOWN,
  BACKSPACE = 127
};

/*
 * One line of the file. "chars" holds the line exactly as it appears on
 * disk; "render" holds the display form with tabs expanded to spaces.
 */
typedef struct EditorRow {
  int size;     /* Bytes in chars. */
  int rsize;    /* Bytes in render. */
  char *chars;  /* Raw contents, NUL-terminated. */
  char *render; /* Display contents, NUL-terminated. */
} EditorRow;

/* All mutable editor state. */
typedef struct EditorConfig {
  int cx, cy;           /* Cursor position in file coordinates. */
  int rx;               /* Cursor column with tabs expanded. */
  int row_off, col_off; /* First visible row and column. */
  int screen_rows;      /* Usable rows, excluding the status bars. */
  int screen_cols;      /* Usable columns. */
  int num_rows;
  EditorRow *row;
  int dirty;      /* Non-zero when there are unsaved changes. */
  char mode;      /* MODE_NORMAL or MODE_INSERT. */
  char *filename; /* NULL for an unnamed buffer. */
  char statusmsg[STATUS_MSG_LEN];
  time_t statusmsg_time;
  struct termios orig_termios; /* Settings to restore when Quill exits. */
} EditorConfig;

static EditorConfig E;

/* Defined later, but used by functions above their definitions. */
static void editor_set_status_message(const char *fmt, ...);
static char *editor_prompt(const char *prompt, void (*callback)(char *, int));

/* UTILITIES */

/* Clear the screen and exit, reporting the failed operation. */
static void die(const char *message) {
  write(STDOUT_FILENO, "\x1b[2J", 4);
  write(STDOUT_FILENO, "\x1b[H", 3);

  perror(message);
  exit(EXIT_FAILURE);
}

/* Allocation helpers that fail loudly rather than returning NULL. */
static void *xmalloc(size_t size) {
  void *ptr = malloc(size == 0 ? 1 : size);
  if (ptr == NULL) {
    die("malloc");
  }
  return ptr;
}

static void *xrealloc(void *ptr, size_t size) {
  void *resized = realloc(ptr, size == 0 ? 1 : size);
  if (resized == NULL) {
    die("realloc");
  }
  return resized;
}

static char *xstrdup(const char *s) {
  size_t len = strlen(s) + 1;
  char *copy = xmalloc(len);
  memcpy(copy, s, len);
  return copy;
}

/* TERMINAL */

/* Restore the terminal settings captured by enable_raw_mode(). */
static void disable_raw_mode(void) {
  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &E.orig_termios) == -1) {
    die("tcsetattr");
  }
}

/*
 * Put the terminal into raw mode so keystrokes arrive immediately and
 * without echo. Registering the restore handler before changing anything
 * guarantees the terminal is usable again on both normal exit and die().
 */
static void enable_raw_mode(void) {
  if (tcgetattr(STDIN_FILENO, &E.orig_termios) == -1) {
    die("tcgetattr");
  }
  atexit(disable_raw_mode);

  struct termios raw = E.orig_termios;
  raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
  raw.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN);
  raw.c_cflag |= CS8;
  raw.c_oflag &= ~(OPOST);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 1;

  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
    die("tcsetattr");
  }
}

/* Read a single key, decoding the escape sequences used by arrow keys. */
static int editor_read_key(void) {
  int nread;
  unsigned char c;

  while ((nread = (int)read(STDIN_FILENO, &c, 1)) != 1) {
    if (nread == -1 && errno != EAGAIN) {
      die("read");
    }
  }

  if (c == '\x1b') {
    char seq[3];
    if (read(STDIN_FILENO, &seq[0], 1) != 1 ||
        read(STDIN_FILENO, &seq[1], 1) != 1) {
      return '\x1b';
    }

    if (seq[0] == '[') {
      switch (seq[1]) {
      case 'A':
        return ARROW_UP;
      case 'B':
        return ARROW_DOWN;
      case 'C':
        return ARROW_RIGHT;
      case 'D':
        return ARROW_LEFT;
      default:
        break;
      }
    }

    return '\x1b';
  }

  return c;
}

/* Query the terminal for the cursor position. Returns 0 on success. */
static int get_cursor_position(int *rows, int *cols) {
  char buf[32];
  size_t i = 0;

  if (write(STDOUT_FILENO, "\x1b[6n", 4) != 4) {
    return -1;
  }

  while (i < sizeof(buf) - 1) {
    if (read(STDIN_FILENO, &buf[i], 1) != 1 || buf[i] == 'R') {
      break;
    }
    i++;
  }

  buf[i] = '\0';
  if (buf[0] != '\x1b' || buf[1] != '[') {
    return -1;
  }
  if (sscanf(&buf[2], "%d;%d", rows, cols) != 2) {
    return -1;
  }

  return 0;
}

/* Determine the terminal size, falling back to a cursor-position query. */
static int get_window_size(int *rows, int *cols) {
  struct winsize ws;

  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
    if (write(STDOUT_FILENO, "\x1b[999C\x1b[999B", 12) != 12) {
      return -1;
    }
    return get_cursor_position(rows, cols);
  }

  *cols = ws.ws_col;
  *rows = ws.ws_row;
  return 0;
}

/* ROW OPERATIONS */

/* Convert a file column to a screen column, expanding tabs. */
static int editor_row_conversion(const EditorRow *row, int cx) {
  int rx = 0;
  int j;

  for (j = 0; j < cx; j++) {
    if (row->chars[j] == '\t') {
      rx += (TAB_STOP - 1) - (rx % TAB_STOP);
    }
    rx++;
  }

  return rx;
}

/* Convert a screen column back to a file column. */
static int editor_row_reverse_conversion(const EditorRow *row, int rx) {
  int curr_rx = 0;
  int cx;

  for (cx = 0; cx < row->size; cx++) {
    if (row->chars[cx] == '\t') {
      curr_rx += (TAB_STOP - 1) - (curr_rx % TAB_STOP);
    }
    curr_rx++;
    if (curr_rx > rx) {
      return cx;
    }
  }

  return cx;
}

/* Rebuild the display form of a row after its contents change. */
static void editor_update_row(EditorRow *row) {
  int tabs = 0;
  int j, idx = 0;

  for (j = 0; j < row->size; j++) {
    if (row->chars[j] == '\t') {
      tabs++;
    }
  }

  free(row->render);
  row->render = xmalloc((size_t)row->size + (size_t)tabs * (TAB_STOP - 1) + 1);

  for (j = 0; j < row->size; j++) {
    if (row->chars[j] == '\t') {
      row->render[idx++] = ' ';
      while (idx % TAB_STOP != 0) {
        row->render[idx++] = ' ';
      }
    } else {
      row->render[idx++] = row->chars[j];
    }
  }

  row->render[idx] = '\0';
  row->rsize = idx;
}

static void editor_free_row(EditorRow *row) {
  free(row->render);
  free(row->chars);
}

/* Insert a new row at the given index, shifting later rows down. */
static void editor_insert_row(int at, const char *s, size_t len) {
  if (at < 0 || at > E.num_rows) {
    return;
  }

  E.row = xrealloc(E.row, sizeof(EditorRow) * (size_t)(E.num_rows + 1));
  memmove(&E.row[at + 1], &E.row[at],
          sizeof(EditorRow) * (size_t)(E.num_rows - at));

  E.row[at].size = (int)len;
  E.row[at].chars = xmalloc(len + 1);
  memcpy(E.row[at].chars, s, len);
  E.row[at].chars[len] = '\0';
  E.row[at].rsize = 0;
  E.row[at].render = NULL;
  editor_update_row(&E.row[at]);

  E.num_rows++;
  E.dirty++;
}

/* Remove a row, shifting later rows up. */
static void editor_delete_row(int at) {
  if (at < 0 || at >= E.num_rows) {
    return;
  }

  editor_free_row(&E.row[at]);
  memmove(&E.row[at], &E.row[at + 1],
          sizeof(EditorRow) * (size_t)(E.num_rows - at - 1));
  E.num_rows--;
  E.dirty++;
}

/* Insert character c at byte offset "at" in a row. */
static void editor_row_insert_char(EditorRow *row, int at, int c) {
  if (at < 0 || at > row->size) {
    at = row->size;
  }

  row->chars = xrealloc(row->chars, (size_t)row->size + 2);
  memmove(&row->chars[at + 1], &row->chars[at], (size_t)(row->size - at + 1));
  row->size++;
  row->chars[at] = (char)c;
  editor_update_row(row);
  E.dirty++;
}

/* Append len bytes from s to the end of a row. */
static void editor_row_append_string(EditorRow *row, const char *s,
                                     size_t len) {
  row->chars = xrealloc(row->chars, (size_t)row->size + len + 1);
  memcpy(&row->chars[row->size], s, len);
  row->size += (int)len;
  row->chars[row->size] = '\0';
  editor_update_row(row);
  E.dirty++;
}

/* Delete the byte at offset "at" in a row. */
static void editor_row_delete_char(EditorRow *row, int at) {
  if (at < 0 || at > row->size) {
    return;
  }

  memmove(&row->chars[at], &row->chars[at + 1], (size_t)(row->size - at));
  row->size--;
  editor_update_row(row);
  E.dirty++;
}

/* EDITOR OPERATIONS */

static void editor_insert_char(int c) {
  if (E.cy == E.num_rows) {
    editor_insert_row(E.num_rows, "", 0);
  }

  editor_row_insert_char(&E.row[E.cy], E.cx, c);
  E.cx++;
}

/* Split the current row at the cursor. */
static void editor_insert_newline(void) {
  if (E.cx == 0) {
    editor_insert_row(E.cy, "", 0);
  } else {
    EditorRow *row = &E.row[E.cy];
    editor_insert_row(E.cy + 1, &row->chars[E.cx], (size_t)(row->size - E.cx));
    row = &E.row[E.cy];
    row->size = E.cx;
    row->chars[row->size] = '\0';
    editor_update_row(row);
  }

  E.cy++;
  E.cx = 0;
}

/* Delete the character before the cursor, joining rows at column 0. */
static void editor_delete_char(void) {
  if (E.cy == E.num_rows || (E.cx == 0 && E.cy == 0)) {
    return;
  }

  EditorRow *row = &E.row[E.cy];
  if (E.cx > 0) {
    editor_row_delete_char(row, E.cx - 1);
    E.cx--;
  } else {
    E.cx = E.row[E.cy - 1].size;
    editor_row_append_string(&E.row[E.cy - 1], row->chars, (size_t)row->size);
    editor_delete_row(E.cy);
    E.cy--;
  }
}

/* FILE I/O */

/* Serialize the buffer to a newly allocated string, one newline per row. */
static char *editor_rows_to_string(int *buf_len) {
  int total = 0;
  int j;

  for (j = 0; j < E.num_rows; j++) {
    total += E.row[j].size + 1;
  }

  *buf_len = total;
  char *buf = xmalloc((size_t)total);
  char *p = buf;

  for (j = 0; j < E.num_rows; j++) {
    memcpy(p, E.row[j].chars, (size_t)E.row[j].size);
    p += E.row[j].size;
    *p++ = '\n';
  }

  return buf;
}

/* Write the buffer to disk, prompting for a name when it has none. */
static void editor_save(void) {
  if (E.filename == NULL) {
    E.filename = editor_prompt("Save as: %s (ESC to cancel)", NULL);
    if (E.filename == NULL) {
      editor_set_status_message("Save aborted");
      return;
    }
  }

  int len;
  char *buf = editor_rows_to_string(&len);
  int fd = open(E.filename, O_WRONLY | O_CREAT | O_TRUNC, 0644);

  if (fd == -1) {
    editor_set_status_message("Can't save! I/O error: %s", strerror(errno));
    free(buf);
    return;
  }

  ssize_t written = write(fd, buf, (size_t)len);
  int saved_errno = errno;
  close(fd);
  free(buf);

  if (written != len) {
    errno = saved_errno;
    editor_set_status_message("Can't save! I/O error: %s", strerror(errno));
    return;
  }

  E.dirty = 0;
  editor_set_status_message("\"%s\" %dL, %db written to disk", E.filename,
                            E.num_rows, len);
}

/*
 * Load a file into the buffer. A path that does not exist yet is treated
 * as a new, empty buffer so it can be created on save.
 */
static void editor_open(const char *filename) {
  FILE *fp = fopen(filename, "r");

  free(E.filename);
  E.filename = xstrdup(filename);

  if (fp == NULL) {
    if (errno == ENOENT) {
      E.dirty = 0;
      return;
    }
    die("fopen");
  }

  char *line = NULL;
  size_t line_cap = 0;
  ssize_t line_len;

  while ((line_len = getline(&line, &line_cap, fp)) != -1) {
    while (line_len > 0 &&
           (line[line_len - 1] == '\n' || line[line_len - 1] == '\r')) {
      line_len--;
    }
    editor_insert_row(E.num_rows, line, (size_t)line_len);
  }

  free(line);
  fclose(fp);
  E.dirty = 0;
}

/* SEARCH */

/*
 * Incremental search callback. Re-runs on every keystroke: Enter and Esc
 * finish the search, arrow keys cycle through matches, and any other key
 * restarts from the cursor.
 */
static void editor_find_callback(char *query, int key) {
  static int last_match = -1;
  static int direction = 1;

  if (key == '\r' || key == '\x1b') {
    last_match = -1;
    direction = -1;
    return;
  } else if (key == ARROW_RIGHT || key == ARROW_DOWN) {
    direction = 1;
  } else if (key == ARROW_LEFT || key == ARROW_UP) {
    direction = -1;
  } else {
    last_match = -1;
    direction = 1;
  }

  if (last_match == -1) {
    direction = 1;
  }

  int current = last_match;
  int i;
  for (i = 0; i < E.num_rows; i++) {
    current += direction;
    if (current == -1) {
      current = E.num_rows - 1;
    } else if (current == E.num_rows) {
      current = 0;
    }

    EditorRow *row = &E.row[current];
    char *match = strstr(row->render, query);
    if (match != NULL) {
      last_match = current;
      E.cy = current;
      E.cx = editor_row_reverse_conversion(row, (int)(match - row->render));
      break;
    }
  }
}

/* Prompt for a search term and move the cursor to the active match. */
static void editor_find(void) {
  int saved_cx = E.cx;
  int saved_cy = E.cy;
  int saved_col_off = E.col_off;
  int saved_row_off = E.row_off;

  char *query =
      editor_prompt("Search: %s (ESC/Arrows/Enter)", editor_find_callback);
  if (query != NULL) {
    free(query);
  } else {
    E.cx = saved_cx;
    E.cy = saved_cy;
    E.col_off = saved_col_off;
    E.row_off = saved_row_off;
  }
}

/* APPEND BUFFER */

/*
 * A small growable buffer. Screen updates are composed here and written
 * with a single write() call, which avoids flicker from partial redraws.
 */
typedef struct AppendBuffer {
  char *b;
  int len;
} AppendBuffer;

#define ABUF_INIT {NULL, 0}

static void abuf_append(AppendBuffer *abuf, const char *s, size_t len) {
  abuf->b = xrealloc(abuf->b, (size_t)abuf->len + len);
  memcpy(&abuf->b[abuf->len], s, len);
  abuf->len += (int)len;
}

static void abuf_free(AppendBuffer *abuf) { free(abuf->b); }

/* OUTPUT */

/* Keep the cursor inside the visible viewport. */
static void editor_scroll(void) {
  E.rx = 0;
  if (E.cy < E.num_rows) {
    E.rx = editor_row_conversion(&E.row[E.cy], E.cx);
  }

  if (E.cy < E.row_off) {
    E.row_off = E.cy;
  }
  if (E.cy >= E.row_off + E.screen_rows) {
    E.row_off = E.cy - E.screen_rows + 1;
  }
  if (E.rx < E.col_off) {
    E.col_off = E.rx;
  }
  if (E.rx >= E.col_off + E.screen_cols) {
    E.col_off = E.rx - E.screen_cols + 1;
  }
}

/* Draw the centered splash screen shown for an empty buffer. */
static void editor_draw_welcome(AppendBuffer *abuf) {
  char welcome[80];
  int welcome_len =
      snprintf(welcome, sizeof(welcome), "Quill Editor %s", QUILL_VERSION);

  if (welcome_len > E.screen_cols) {
    welcome_len = E.screen_cols;
  }

  abuf_append(abuf, "~", 1);

  int padding = (E.screen_cols - welcome_len) / 2 - 1;
  while (padding-- > 0) {
    abuf_append(abuf, " ", 1);
  }

  abuf_append(abuf, welcome, (size_t)welcome_len);
}

/* Draw the visible portion of the file, marking empty rows with '~'. */
static void editor_draw_rows(AppendBuffer *abuf) {
  int y;

  for (y = 0; y < E.screen_rows - 1; y++) {
    int filerow = y + E.row_off;

    if (filerow < E.num_rows) {
      int len = E.row[filerow].rsize - E.col_off;
      if (len < 0) {
        len = 0;
      }
      abuf_append(abuf, &E.row[filerow].render[E.col_off], (size_t)len);
    } else if (E.num_rows == 0 && y == E.screen_rows / 2) {
      editor_draw_welcome(abuf);
    } else {
      abuf_append(abuf, "~", 1);
    }

    abuf_append(abuf, "\x1b[K", 3); /* Clear the rest of the line. */
    abuf_append(abuf, "\r\n", 2);
  }
}

/* Draw the inverted status bar: file state on the left, position on the right.
 */
static void editor_draw_status_bar(AppendBuffer *abuf) {
  char status[80];
  char rstatus[32];

  abuf_append(abuf, "\x1b[7m", 4);

  int len = snprintf(status, sizeof(status), "%.20s - %d line%s  %s%s",
                     E.filename ? E.filename : "[No Name]", E.num_rows,
                     E.num_rows == 1 ? "" : "s",
                     E.mode == MODE_NORMAL ? "NORMAL" : "INSERT",
                     E.dirty ? " (modified)" : "");
  int rlen = snprintf(rstatus, sizeof(rstatus), "%d/%d", E.cy + 1, E.num_rows);

  if (len > E.screen_cols) {
    len = E.screen_cols;
  }

  abuf_append(abuf, status, (size_t)len);

  while (len < E.screen_cols) {
    if (E.screen_cols - len == rlen) {
      abuf_append(abuf, rstatus, (size_t)rlen);
      break;
    }
    abuf_append(abuf, " ", 1);
    len++;
  }

  abuf_append(abuf, "\x1b[m", 3);
  abuf_append(abuf, "\r\n", 2);
}

/* Draw the message bar, hiding messages after five seconds. */
static void editor_draw_message_bar(AppendBuffer *abuf) {
  abuf_append(abuf, "\x1b[K", 3);

  int msg_len = (int)strlen(E.statusmsg);
  if (msg_len > E.screen_cols) {
    msg_len = E.screen_cols;
  }

  if (msg_len > 0 && time(NULL) - E.statusmsg_time < 5) {
    abuf_append(abuf, E.statusmsg, (size_t)msg_len);
  }
}

/* Compose and flush a full frame. */
static void editor_refresh_screen(void) {
  editor_scroll();

  AppendBuffer abuf = ABUF_INIT;

  abuf_append(&abuf, "\x1b[?25l", 6); /* Hide the cursor while drawing. */
  abuf_append(&abuf, "\x1b[H", 3);    /* Move to the top-left corner. */

  editor_draw_rows(&abuf);
  editor_draw_status_bar(&abuf);
  editor_draw_message_bar(&abuf);

  char buf[32];
  snprintf(buf, sizeof(buf), "\x1b[%d;%dH", (E.cy - E.row_off) + 1,
           (E.rx - E.col_off) + 1);
  abuf_append(&abuf, buf, strlen(buf));

  abuf_append(&abuf, "\x1b[?25h", 6); /* Show the cursor again. */

  write(STDOUT_FILENO, abuf.b, (size_t)abuf.len);
  abuf_free(&abuf);
}

static void editor_set_status_message(const char *fmt, ...) {
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(E.statusmsg, sizeof(E.statusmsg), fmt, ap);
  va_end(ap);

  E.statusmsg_time = time(NULL);
}

/* INPUT */

/*
 * Show a one-line prompt in the message bar and collect input. The callback,
 * when provided, runs after every keystroke so callers can implement live
 * previews such as incremental search.
 */
static char *editor_prompt(const char *prompt, void (*callback)(char *, int)) {
  size_t buf_size = 128;
  size_t buf_len = 0;
  char *buf = xmalloc(buf_size);
  buf[0] = '\0';

  for (;;) {
    editor_set_status_message(prompt, buf);
    editor_refresh_screen();

    int c = editor_read_key();

    if (c == BACKSPACE) {
      if (buf_len != 0) {
        buf[--buf_len] = '\0';
      }
    } else if (c == '\x1b') {
      editor_set_status_message("");
      if (callback != NULL) {
        callback(buf, c);
      }
      free(buf);
      return NULL;
    } else if (c == '\r' && buf_len != 0) {
      editor_set_status_message("");
      if (callback != NULL) {
        callback(buf, c);
      }
      return buf;
    } else if (c != ARROW_LEFT && c != ARROW_RIGHT && c != ARROW_UP &&
               c != ARROW_DOWN && c < 128 && !iscntrl(c)) {
      if (buf_len == buf_size - 1) {
        buf_size *= 2;
        buf = xrealloc(buf, buf_size);
      }
      buf[buf_len++] = (char)c;
      buf[buf_len] = '\0';
    }

    if (callback != NULL) {
      callback(buf, c);
    }
  }
}

/* Move the cursor by one position/line, clamping to the current row. */
static void editor_move_cursor(int key) {
  EditorRow *row = (E.cy >= E.num_rows) ? NULL : &E.row[E.cy];

  switch (key) {
  case 'h':
  case ARROW_LEFT:
    if (E.cx != 0) {
      E.cx--;
    } else if (E.cy > 0) {
      E.cy--;
      E.cx = E.row[E.cy].size;
    }
    break;

  case 'l':
  case ARROW_RIGHT:
    if (row != NULL && E.cx < row->size) {
      E.cx++;
    } else if (E.cy < E.num_rows) {
      E.cy++;
      E.cx = 0;
    }
    break;

  case 'k':
  case ARROW_UP:
    if (E.cy != 0) {
      E.cy--;
    }
    break;

  case 'j':
  case ARROW_DOWN:
    if (E.cy < E.num_rows) {
      E.cy++;
    }
    break;

  default:
    break;
  }

  row = (E.cy >= E.num_rows) ? NULL : &E.row[E.cy];
  int len = (row != NULL) ? row->size : 0;
  if (E.cx > len) {
    E.cx = len;
  }
}

/* Handle a single keystroke according to the current mode. */
static void editor_process_keypress(void) {
  static int quit_armed = 0;
  int c = editor_read_key();

  switch (c) {
  case CTRL_KEY('i'): /* Tab */
    E.mode = MODE_INSERT;
    break;

  case CTRL_KEY('n'):
  case '\x1b':
    E.mode = MODE_NORMAL;
    break;

  case CTRL_KEY('s'):
    editor_save();
    break;

  case CTRL_KEY('f'):
    editor_find();
    break;

  case '\r':
    if (E.mode == MODE_INSERT) {
      editor_insert_newline();
    } else {
      editor_move_cursor(ARROW_DOWN);
    }
    break;

  case BACKSPACE:
    if (E.mode == MODE_INSERT) {
      editor_delete_char();
    } else {
      editor_move_cursor(ARROW_LEFT);
    }
    break;

  case CTRL_KEY('q'):
    if (E.dirty && !quit_armed) {
      editor_set_status_message(
          "Unsaved changes; press Ctrl-Q again to quit without saving.");
      quit_armed = 1;
      return;
    }
    write(STDOUT_FILENO, "\x1b[2J", 4); /* Clear the screen. */
    write(STDOUT_FILENO, "\x1b[H", 3);  /* Park the cursor top-left. */
    exit(EXIT_SUCCESS);

  case 'h':
  case 'j':
  case 'k':
  case 'l':
    if (E.mode == MODE_NORMAL) {
      editor_move_cursor(c);
    } else {
      editor_insert_char(c);
    }
    break;

  case ARROW_UP:
  case ARROW_DOWN:
  case ARROW_LEFT:
  case ARROW_RIGHT:
    editor_move_cursor(c);
    break;

  case CTRL_KEY('h'): /* Ctrl-H, ignored. */
  case CTRL_KEY('l'): /* Ctrl-L, ignored. */
    break;

  default:
    if (E.mode == MODE_INSERT) {
      editor_insert_char(c);
    }
    break;
  }

  quit_armed = 0;
}

/* INITIALIZATION */

static void init_editor(void) {
  E.cx = 0;
  E.cy = 0;
  E.rx = 0;
  E.row_off = 0;
  E.col_off = 0;
  E.num_rows = 0;
  E.row = NULL;
  E.dirty = 0;
  E.mode = MODE_NORMAL;
  E.filename = NULL;
  E.statusmsg[0] = '\0';
  E.statusmsg_time = 0;

  if (get_window_size(&E.screen_rows, &E.screen_cols) == -1) {
    die("get_window_size");
  }

  /* Reserve the last two rows for the status bar and message bar. */
  E.screen_rows -= 2;
  if (E.screen_rows < 1) {
    E.screen_rows = 1;
  }
  if (E.screen_cols < 1) {
    E.screen_cols = 1;
  }
}

static void print_usage(FILE *stream, const char *program) {
  fprintf(stream, "Usage: %s [file]\n", program);
}

int main(int argc, char *argv[]) {
  if (argc > 1 &&
      (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
    print_usage(stdout, argv[0]);
    return EXIT_SUCCESS;
  }

  if (argc > 1 &&
      (strcmp(argv[1], "-v") == 0 || strcmp(argv[1], "--version") == 0)) {
    printf("quill %s\n", QUILL_VERSION);
    return EXIT_SUCCESS;
  }

  if (argc > 2) {
    print_usage(stderr, argv[0]);
    return EXIT_FAILURE;
  }

  enable_raw_mode();
  init_editor();

  if (argc == 2) {
    editor_open(argv[1]);
  }

  editor_set_status_message("HELP: Ctrl-S save | Ctrl-Q quit | Ctrl-F find | "
                            "Tab insert | Esc normal");

  for (;;) {
    editor_refresh_screen();
    editor_process_keypress();
  }
}

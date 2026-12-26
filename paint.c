#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <string.h>

static struct termios orig_termios;
static volatile sig_atomic_t is_running = 0;

static void write_all(int fd, const char *s, size_t len) {
    size_t off = 0;
    while(off < len) {
        ssize_t n = write(fd, s + off, len - off);
        if(n <= 0) break;
        off += (size_t)n;
    }
}

static void disable_raw_mode(void) {
    if(!is_running) return;

    static const char disable_seq[] =
        "\x1b[?1003l" 
        "\x1b[?1006l"  
        "\x1b[?25h"    
        "\x1b[?1049l"; 

    write_all(STDOUT_FILENO, disable_seq, sizeof(disable_seq) - 1);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
    is_running = 0;
}

static void handle_signal(int sig) {
    disable_raw_mode();
    _exit(128 + sig);
}

static void enable_raw_mode(void) {
    if(tcgetattr(STDIN_FILENO, &orig_termios) == -1) {
        perror("tcgetattr");
        exit(EXIT_FAILURE);
    }

    atexit(disable_raw_mode);

    struct sigaction sa;
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct termios raw = orig_termios;
    raw.c_lflag &= ~(ECHO | ICANON);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;

    if(tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
        perror("tcsetattr");
        exit(EXIT_FAILURE);
    }

    is_running = 1;

    static const char enable_seq[] =
        "\x1b[?1049h"  
        "\x1b[?25l"    
        "\x1b[?1003h"  
        "\x1b[?1006h"; 

    write_all(STDOUT_FILENO, enable_seq, sizeof(enable_seq) - 1);
}

typedef struct {
    int btn;
    int x;
    int y;
    int is_release; 
} MouseEvent;

static int parse_sgr(const char *s, size_t len, size_t *consumed, MouseEvent *out) {
    if(len < 3) return 0; 
    if(s[0] != '\x1b' || s[1] != '[' || s[2] != '<') return -1;

    size_t i = 3;
    int vals[3] = {0, 0, 0};

    for(int k = 0; k < 3; k++) {
        if(i >= len) return 0;
        if(s[i] < '0' || s[i] > '9') return -1;
        long v = 0;
        while(i < len && s[i] >= '0' && s[i] <= '9') {
            v = v*10 + (s[i]-'0');
            if(v > 100000) return -1;
            i++;
        }
        vals[k] = (int)v;
        if(k < 2) {
            if(i >= len) return 0;
            if(s[i] != ';') return -1;
            i++;
        }
    }

    if(i >= len) return 0;
    if(s[i] != 'M' && s[i] != 'm') return -1;

    out->btn = vals[0];
    out->x = vals[1];
    out->y = vals[2];
    out->is_release = (s[i] == 'm') ? 1 : 0;
    *consumed = i + 1;
    return 1;
}

typedef struct {
    int cols;
    int rows;
    uint8_t *cells;
    uint8_t *colors;
    uint8_t pen;
} Canvas;

static void render_cell(const Canvas *c, int x, int y) {
    uint8_t mask = c->cells[(y - 1) * c->cols + (x - 1)];
    uint8_t color = c->colors[(y - 1) * c->cols + (x - 1)];
    char out[32];
    int len = snprintf(out, sizeof(out), "\x1b[%d;%dH\x1b[%dm", y, x, color ? 30 + color : 39);

    if(mask == 0) out[len++] = ' ';
    else {
        out[len++] = (char)0xE2;
        out[len++] = (char)(0xA0 | ((mask >> 6) & 0x03));
        out[len++] = (char)(0x80 | (mask & 0x3F));
    }

    memcpy(out + len, "\x1b[39m", 5);
    len += 5;

    write_all(STDOUT_FILENO, out, (size_t)len);
}

static const uint8_t braille_map[4][2] = {
    {0x01, 0x08},
    {0x02, 0x10},
    {0x04, 0x20},
    {0x40, 0x80}
};

static void set_pixel(Canvas *c, int px, int py, int on) {
    if(px < 0 || px >= c->cols * 2 || py < 0 || py >= c->rows * 4) return;

    int cx = px / 2, cy = py / 4;
    uint8_t *cell = &c->cells[cy * c->cols + cx];
    uint8_t *color = &c->colors[cy * c->cols + cx];
    uint8_t bit = braille_map[py % 4][px % 2];
    uint8_t updated = on ? (uint8_t)(*cell | bit) : (uint8_t)(*cell & ~bit);

    uint8_t new_color = on ? c->pen : *color;

    if(updated == *cell && new_color == *color) return;
    *cell = updated;
    *color = new_color;
    render_cell(c, cx + 1, cy + 1);
}

#define DRAW_RADIUS 1
#define ERASE_RADIUS 2

static void stamp_brush(Canvas *c, int px, int py, int on) {
    int r = on ? DRAW_RADIUS : ERASE_RADIUS;
    int limit = on ? r * r : r * r + r;

    for(int dy = -r; dy <= r; dy++) {
        for(int dx = -r; dx <= r; dx++) {
            if(dx * dx + dy * dy <= limit) set_pixel(c, px + dx, py + dy, on);
        }
    }
}

static void draw_line(Canvas *c, int x0, int y0, int x1, int y1, int on) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;

    while(1) {
        stamp_brush(c, x0, y0, on);
        if(x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if(e2 >= dy) { err += dy; x0 += sx; }
        if(e2 <= dx) { err += dx; y0 += sy; }
    }
}

typedef struct {
    int erasing;
    int last_x;
    int last_y;
    int has_last;
} AppState;

static void clear_canvas(Canvas *c) {
    memset(c->cells, 0, (size_t)c->cols * (size_t)c->rows);
    write_all(STDOUT_FILENO, "\x1b[2J", 4);
}

static void handle_mouse(Canvas *c, AppState *st, const MouseEvent *ev) {
    if(ev->btn & (64 | 128)) return;

    int button = ev->btn & 3;

    if(ev->is_release || (button != 0 && button != 2)) {
        st->has_last = 0;
        return;
    }

    if(!(ev->btn & 32)) st->has_last = 0;

    int px = (ev->x - 1) * 2 + 1;
    int py = (ev->y - 1) * 4 + 1;
    int on = (button == 0) && !st->erasing;

    if(st->has_last) draw_line(c, st->last_x, st->last_y, px, py, on);
    else stamp_brush(c, px, py, on);

    st->last_x = px;
    st->last_y = py;
    st->has_last = 1;
}

int main(void) {
    struct winsize ws;
    if(ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0 || ws.ws_row == 0) {
        fprintf(stderr, "paint: could not get terminal size\n");
        return EXIT_FAILURE;
    }

    Canvas canvas = { .cols = ws.ws_col, .rows = ws.ws_row };
    canvas.cells = calloc((size_t)canvas.cols * (size_t)canvas.rows, 1);
    canvas.colors = calloc((size_t)canvas.cols * (size_t)canvas.rows, 1);
    if(!canvas.cells || !canvas.colors) {
        perror("calloc");
        return EXIT_FAILURE;
    }

    enable_raw_mode();
    AppState state = {0};
    char pending[1024];
    size_t pending_len = 0;

    while(1) {
        if(pending_len == sizeof(pending)) memmove(pending, pending + 1, --pending_len);
        ssize_t n = read(STDIN_FILENO, pending + pending_len, sizeof(pending) - pending_len);
        if(n <= 0) break;
        pending_len += (size_t)n;

        size_t i = 0;
        int should_quit = 0;

        while(i < pending_len) {
            if(pending[i] == '\x1b') {
                MouseEvent ev;
                size_t consumed = 0;
                int rc = parse_sgr(pending + i, pending_len - i, &consumed, &ev);
                if(rc == 1) {
                    handle_mouse(&canvas, &state, &ev);
                    i += consumed;
                    continue;
                } 
                else if (rc == 0) break; 
                else {
                    i += 1; 
                    continue;
                }
            }

            char c = pending[i];
            if(c == 'q') {
                should_quit = 1;
                break;
            }
            if(c == 'c') {
                clear_canvas(&canvas);
                state.has_last = 0;
            }
            else if(c == 'e') state.erasing = !state.erasing;
            else if(c >= '0' && c <= '7') canvas.pen = (uint8_t)(c - '0');
            i += 1;
        }

        if(should_quit) break;
        if(i > 0) {
            memmove(pending, pending + i, pending_len - i);
            pending_len -= i;
        }
    }

    free(canvas.cells);
    free(canvas.colors);
    return 0;
}
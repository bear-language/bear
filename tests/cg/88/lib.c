#include <stdarg.h>
#include <stddef.h>

typedef struct {
    float x, y;
} Vec2;
typedef struct {
    double d;
    int i;
} Mixed;
typedef struct {
    unsigned char r, g, b;
} Rgb;
typedef struct {
    long long v[4];
} Big;
typedef struct {
    Vec2 pos;
    Rgb color;
} Nested;
typedef struct {
} Empty;
typedef union {
    int i;
    float f;
} Num;
typedef struct {
    const char* ptr;
    size_t len;
} Str;

Vec2 cg88_vec2(Vec2 a, Vec2 b) { return (Vec2){a.x + b.x, a.y + b.y}; }
Mixed cg88_mixed(Mixed m) { return (Mixed){m.d + 0.5, m.i + 1}; }
Rgb cg88_rgb(Rgb c) { return (Rgb){c.b, c.g, c.r}; }
Big cg88_big(Big b, long long n) {
    b.v[3] += n;
    return b;
}
Nested cg88_nested(Nested n) {
    return (Nested){{n.pos.y, n.pos.x}, {n.color.r, n.color.g, n.color.b * 2}};
}
Num cg88_num(Num n) { return (Num){.i = n.i + 1}; }
int cg88_empty(Empty e, int n) { return n; }

long long cg88_full(long long a, long long b, long long c, long long d, long long e, Mixed m, Str s,
                    long long f) {
    return s.ptr[2] == 'c' ? a + b + c + d + e + m.i + (long long)s.len + f : -1;
}

int cg88_sum(int n, ...) {
    va_list args;
    va_start(args, n);
    int sum = 0;
    for (int i = 0; i < n; i++) {
        Big b = va_arg(args, Big);
        Rgb c = va_arg(args, Rgb);
        sum += b.v[0] + b.v[1] + b.v[2] + b.v[3] + c.r + c.g + c.b;
    }
    va_end(args);
    return sum;
}

Vec2 cg88_bear_vec2(Vec2 v, float k);
Big cg88_bear_big(Big b);
signed char cg88_bear_small(signed char a, _Bool b);

int cg88_callbacks(void) {
    Vec2 v = cg88_bear_vec2((Vec2){1, 2}, 3);
    Big b = {{1, 2, 3, 4}};
    Big out = cg88_bear_big(b);
    return v.x != 3 || v.y != 6 || b.v[0] != 1 || out.v[0] != 100 || out.v[3] != 4
           || cg88_bear_small(-5, 1) != -5;
}

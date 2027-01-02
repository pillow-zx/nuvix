#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/printk.h>
#include <nuvix/string.h>

#define FMT_ALT   (1U << 0)
#define FMT_ZERO  (1U << 1)
#define FMT_UPPER (1U << 2)
#define FMT_LEFT  (1U << 3)

enum fmt_length {
    FMT_INT,
    FMT_LONG,
    FMT_LLONG,
    FMT_SIZE,
};

struct fmt_buf {
    char *buf;
    size_t size;
    int len;
    int err;
};

struct fmt_spec {
    unsigned int flags;
    unsigned int width;
    enum fmt_length length;
    unsigned int base;
    char sign;
};

static void buf_putc(struct fmt_buf *out, char c)
{
    if (out->err)
        return;
    if (out->len == __INT_MAX__) {
        out->err = -EOVERFLOW;
        return;
    }
    if (out->buf && out->size && (size_t)out->len < out->size - 1)
        out->buf[out->len] = c;
    ++out->len;
}

static void buf_pad(struct fmt_buf *out, char c, unsigned int count)
{
    while (count-- && !out->err)
        buf_putc(out, c);
}

static void buf_puts(struct fmt_buf *out, const char *s, size_t n)
{
    while (n-- && !out->err)
        buf_putc(out, *s++);
}

static void parse_spec(const char **fmtp, struct fmt_spec *spec)
{
    const char *fmt = *fmtp;

    *spec = (struct fmt_spec){0};
    for (;; ++fmt) {
        if (*fmt == '#')
            spec->flags |= FMT_ALT;
        else if (*fmt == '-')
            spec->flags |= FMT_LEFT;
        else if (*fmt == '0')
            spec->flags |= FMT_ZERO;
        else
            break;
    }
    if (spec->flags & FMT_LEFT)
        spec->flags &= ~FMT_ZERO;
    while (*fmt >= '0' && *fmt <= '9') {
        spec->width = spec->width * 10 + (unsigned int)(*fmt - '0');
        ++fmt;
    }
    if (*fmt == 'z') {
        spec->length = FMT_SIZE;
        ++fmt;
    } else if (*fmt == 'l') {
        ++fmt;
        if (*fmt == 'l') {
            spec->length = FMT_LLONG;
            ++fmt;
        } else {
            spec->length = FMT_LONG;
        }
    }
    *fmtp = fmt;
}

static long long arg_signed(va_list *args, enum fmt_length length)
{
    switch (length) {
    case FMT_SIZE:
        return va_arg(*args, ssize_t);
    case FMT_LLONG:
        return va_arg(*args, long long);
    case FMT_LONG:
        return va_arg(*args, long);
    default:
        return va_arg(*args, int);
    }
}

static unsigned long long arg_unsigned(va_list *args, enum fmt_length length)
{
    switch (length) {
    case FMT_SIZE:
        return va_arg(*args, size_t);
    case FMT_LLONG:
        return va_arg(*args, unsigned long long);
    case FMT_LONG:
        return va_arg(*args, unsigned long);
    default:
        return va_arg(*args, unsigned int);
    }
}

static void format_text(struct fmt_buf *out, const char *s, size_t len,
                        const struct fmt_spec *spec)
{
    unsigned int pad = spec->width > len ? spec->width - len : 0;

    if (!(spec->flags & FMT_LEFT))
        buf_pad(out, ' ', pad);
    buf_puts(out, s, len);
    if (spec->flags & FMT_LEFT)
        buf_pad(out, ' ', pad);
}

static void format_number(struct fmt_buf *out, unsigned long long value,
                          const struct fmt_spec *spec)
{
    const char *digits =
        (spec->flags & FMT_UPPER) ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[3 * sizeof(value)];
    char *end = tmp + sizeof(tmp);
    char *p = end;
    char prefix[2];
    unsigned int prefix_len = 0;
    unsigned int num_len;
    unsigned int pad_len = 0;

    if (spec->sign) {
        prefix[prefix_len++] = spec->sign;
    } else if ((spec->flags & FMT_ALT) && spec->base == 8) {
        prefix[prefix_len++] = '0';
    } else if ((spec->flags & FMT_ALT) && spec->base == 16) {
        prefix[prefix_len++] = '0';
        prefix[prefix_len++] = (spec->flags & FMT_UPPER) ? 'X' : 'x';
    }

    do {
        *--p = digits[value % spec->base];
        value /= spec->base;
    } while (value);

    num_len = (unsigned int)(end - p);
    if (spec->width > prefix_len + num_len)
        pad_len = spec->width - (prefix_len + num_len);

    if (!(spec->flags & (FMT_ZERO | FMT_LEFT)))
        buf_pad(out, ' ', pad_len);
    buf_puts(out, prefix, prefix_len);
    if (spec->flags & FMT_ZERO)
        buf_pad(out, '0', pad_len);
    buf_puts(out, p, num_len);
    if (spec->flags & FMT_LEFT)
        buf_pad(out, ' ', pad_len);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
    struct fmt_buf out = {.buf = buf, .size = size};
    va_list ap;

    va_copy(ap, args);
    while (*fmt && !out.err) {
        struct fmt_spec spec;

        if (*fmt != '%') {
            buf_putc(&out, *fmt++);
            continue;
        }
        ++fmt;
        parse_spec(&fmt, &spec);
        switch (*fmt) {
        case '%':
            buf_putc(&out, '%');
            break;
        case 'c': {
            char c = (char)va_arg(ap, int);

            format_text(&out, &c, 1, &spec);
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);

            if (!s)
                s = "(null)";
            format_text(&out, s, strlen(s), &spec);
            break;
        }
        case 'd': {
            long long value = arg_signed(&ap, spec.length);
            unsigned long long magnitude = (unsigned long long)value;

            spec.base = 10;
            if (value < 0) {
                spec.sign = '-';
                magnitude = 0ULL - magnitude;
            }
            format_number(&out, magnitude, &spec);
            break;
        }
        case 'o':
        case 'u':
        case 'x':
        case 'X': {
            unsigned long long value = arg_unsigned(&ap, spec.length);

            if (*fmt == 'o')
                spec.base = 8;
            else
                spec.base = *fmt == 'u' ? 10 : 16;
            if (*fmt == 'X')
                spec.flags |= FMT_UPPER;
            if (!value)
                spec.flags &= ~FMT_ALT;
            format_number(&out, value, &spec);
            break;
        }
        case 'p':
            spec.base = 16;
            spec.flags |= FMT_ALT;
            format_number(&out, (uintptr_t)va_arg(ap, void *), &spec);
            break;
        default:
            out.err = -EINVAL;
            break;
        }
        if (*fmt)
            ++fmt;
    }
    va_end(ap);

    if (out.buf && out.size)
        out.buf[(size_t)out.len < out.size ? (size_t)out.len : out.size - 1] =
            '\0';
    return out.err ? out.err : out.len;
}

int vsprintf(char *buf, const char *fmt, va_list args)
{
    return vsnprintf(buf, buf ? SIZE_MAX : 0, fmt, args);
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list args;
    int len;

    va_start(args, fmt);
    len = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return len;
}

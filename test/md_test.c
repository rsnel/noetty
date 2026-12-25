/* md_test.c - prints a markdown file through md.c, in pieces of n bytes
 *
 * usage: md_test FILE N, NO_COLOR as always */
#include <stdarg.h>
#include "../verbose.h"
#include "../buf.h"
#include "../md.h"
#include "../ui.h"

static const char *names[] = { "dim", "bold", "it", "ul", "del", "red", "green", "yellow", "cyan" };
static style_t cur;

int ui_width(void) { return 80; }

int ui_text_width(const char *s, size_t len) {
	int n = 0;
	while (len--) if ((*s++ & 0xc0) != 0x80) n++;
	return n;
}

// styles become tags
static void set(style_t style) {
	if (style == cur) return;
	if (cur) printf("}");
	if (style) printf("{");
	for (int i = 0; i < 9; i++) if (style & (1u<<i)) printf("%s:", names[i]);
	cur = style;
}

void ui_text(style_t style, const char *s, size_t len) {
	for (; len--; s++) {
		set(*s == '\n'?PLAIN:style);
		putchar(*s);
	}
}

void ui_printf(style_t style, const char *fmt, ...) {
	char s[4096];
	va_list ap;
	va_start(ap, fmt);
	ui_text(style, s, vsnprintf(s, sizeof(s), fmt, ap));
	va_end(ap);
}

int main(int argc, char **argv) {
	static char data[1<<20];
	size_t len, n, step;
	FILE *fp;

	verbose_init(argv[0]);
	if (argc != 3 || !(fp = fopen(argv[1], "r"))) FATAL("usage: md_test FILE N");
	len = fread(data, 1, sizeof(data), fp);
	fclose(fp);
	step = atoi(argv[2]);
	for (size_t i = 0; i < len; i += n) {
		n = len - i < step?len - i:step;
		md_text(data + i, n);
	}
	md_end();
	set(PLAIN);

	return 0;
}

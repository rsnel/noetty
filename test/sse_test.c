/* sse_test.c - assembles the stream in a file, prints JSON or "unknown" */
#include "../verbose.h"
#include "../sse.h"

int main(int argc, char **argv) {
	static char data[1<<22];
	size_t len;
	json_t *j;
	FILE *fp;

	verbose_init(argv[0]);
	if (argc != 2 || !(fp = fopen(argv[1], "r"))) FATAL("usage: sse_test FILE");
	len = fread(data, 1, sizeof(data), fp);
	fclose(fp);
	if ((j = sse_assemble(data, len))) json_dumpf(j, stdout, JSON_COMPACT|JSON_SORT_KEYS);
	else printf("unknown");
	printf("\n");
	json_decref(j);

	return 0;
}

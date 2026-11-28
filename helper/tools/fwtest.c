// Offline check of the Realtek patch parser: fwtest <patch file> [rom version]
#include "bt.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

void log_line(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	putchar('\n');
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 1;
	FILE *f = fopen(argv[1], "rb");
	if (!f)
		return 1;
	static uint8_t data[1 << 20];
	const size_t size = fread(data, 1, sizeof(data), f);
	fclose(f);
	const uint8_t rom = argc > 2 ? (uint8_t)atoi(argv[2]) : 1;
	char why[128] = { 0 };
	size_t len = 0;
	uint8_t *patch = realtek_patch(data, size, rom, &len, why, sizeof(why));
	if (!patch)
	{
		printf("FAILED: %s\n", why);
		return 2;
	}
	printf("OK: %u bytes, %u fragments; starts", (unsigned)len, (unsigned)((len + 251) / 252));
	for (int i = 0; i < 8; ++i)
		printf(" %02x", patch[i]);
	printf(", ends");
	for (size_t i = len - 8; i < len; ++i)
		printf(" %02x", patch[i]);
	printf("\n");
	free(patch);
	return 0;
}

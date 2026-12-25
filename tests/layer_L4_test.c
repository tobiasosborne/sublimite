/* check-layers L4: linked --whole-archive against lower layers only. */
#include <stdio.h>

#include "tabs/tabs.h"
#include "viewport/viewport.h"

int main(void)
{
	if (!viewport_wrap_default("README") || viewport_wrap_default("main.c")) {
		fputs("layer_L4_test: wrong wrap default\n", stderr);
		return 1;
	}
	base_arena arena;
	tabs *set;
	if (base_arena_init(&arena, 4096) != 0 || !tabs_init(&arena, 1, &set) || tabs_count(set) != 0) {
		fputs("layer_L4_test: no empty tab set\n", stderr);
		return 1;
	}
	base_arena_free(&arena);
	return 0;
}

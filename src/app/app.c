#include "app/app.h"

#include <string.h>

#include "os/os.h"

size_t app_smoke(void)
{
	return strlen(os_app_id());
}

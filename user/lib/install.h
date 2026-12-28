/* Installing a package from a window: say what it is, what it may do and who
   signed it, ask, and do it. For Files and Applications. */
#pragma once
#include "ui.h"

enum install_result { INSTALL_DONE, INSTALL_FAILED, INSTALL_CANCELLED };

/* The package file `path`. `said` gets what /bin/app said at the end. */
enum install_result install_package(struct ui *ui, const char *path, char *said, size_t size);

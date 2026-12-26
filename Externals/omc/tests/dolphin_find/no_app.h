// The online library's own client looks for the YouGame app in a folder named after the user. These
// tests give it a user nobody has, so it never reaches a real app running on the build machine.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include <unistd.h>
static inline uid_t omc_test_nobody(void) { return static_cast<uid_t>(-2); }
#define getuid omc_test_nobody

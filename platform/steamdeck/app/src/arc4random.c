// arc4random, for glibc older than 2.36.
//
// Nothing in RommDeck asks for random numbers this way. The static libstdc++
// we link (GCC 12) drags in std::random_device behind std::locale, and that
// refers to arc4random, which glibc only grew in 2.36. One unused symbol was
// enough to keep the AppImage off Ubuntu 22.04 and everything else that old.
// Defined here, the linker takes ours and never asks the system's libc for it.
// getrandom() has been around since glibc 2.25; /dev/urandom since forever.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/random.h>
#include <unistd.h>

uint32_t arc4random(void)
{
	uint32_t v;
	ssize_t n;
	do
		n = getrandom(&v, sizeof v, 0);
	while (n < 0 && errno == EINTR);
	if (n == (ssize_t)sizeof v)
		return v;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, &v, sizeof v);
		close(fd);
		if (n == (ssize_t)sizeof v)
			return v;
	}
	abort(); // arc4random can't fail, so neither can this; glibc's aborts too
}

/* Userspace stand-in so src/hako_power.c builds outside the kernel. */
#include <linux/types.h>
static inline u64 div64_u64_rem(u64 n, u64 d, u64 *rem)
{
	*rem = n % d;
	return n / d;
}

static inline u64 div_u64(u64 n, u32 d)
{
	return n / d;
}

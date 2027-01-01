// A function that no library has: the program goes on with 0, as it does on a phone.
#include "bench.h"
extern long nobody_has_it(long a);
extern long nobody_has_this_either(long a);
static long __attribute__((noinline)) through_a_jump(long a) { return nobody_has_this_either(a); }
int main(void)
{
    check(nobody_has_it(5) == 0, "a call of a function that is not there answers 0");
    check(through_a_jump(7) == 0, "so does a jump to one");
    for (int i = 0; i < 1000; i++)
        if (nobody_has_it(i) || through_a_jump(i)) return 2;
    check(1, "a thousand times");
    return finish();
}

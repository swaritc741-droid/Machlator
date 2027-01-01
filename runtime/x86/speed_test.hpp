#pragma once
#include <string>

namespace machlator::x86 {
// The launcher's speed test: the tasks of speed/speed_tests.inl as the phone's own code and, when [program] names it, as
// the program for Intel Macs, its code translated. For a process of its own: what the translator is started with holds
// until the end. [order]: MACHLATOR_X86_ORDER of guest.cpp. A line for each task: name, nanoseconds of a step on the
// phone, the same translated (0: not run), "1" when both came to the same result; tabs between them. Lines that begin
// with '#' are remarks.
std::string speed_test(const std::string& program, int order);
}  // namespace machlator::x86

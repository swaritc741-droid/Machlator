// frameworks_core.cpp for the PC build of the application extras test: its arm64 stubs (the variadic calls of the Darwin
// ABI) are left out. The headers come first, so that their own asm labels stay.
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define __asm__(...)
#include "../../runtime/frameworks/frameworks_core.cpp"

// For the test: the choice of the application's delegate, which NSApplicationMain makes once in a process.
namespace machlator::frameworks {
objc::ObjcClass* app_delegate_class_for_test(const std::vector<std::string>& files, const void* caller) {
    return app_delegate_class(files, "Test", caller);
}
}  // namespace machlator::frameworks

// The system framework JavaNativeFoundation for a Java runtime that does not bring one (java_native_foundation.cpp).
#pragma once

#include <string>

namespace machlator::loader {
class SymbolResolver;
}

namespace machlator::engines::java {

// Once the game's libjvm.dylib is mapped, before the libraries that need the framework are. `created_vms`: its function
// JNI_GetCreatedJavaVMs. Does nothing where the Java runtime has a JavaNativeFoundation.framework of its own.
void provide_native_foundation(loader::SymbolResolver& resolver, const std::string& libjvm, void* created_vms);

}  // namespace machlator::engines::java

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../loader/macho_mapper.hpp"
#include "../loader/symbol_resolver.hpp"
#include "../x86/guest.hpp"

namespace machlator::objc {

using SEL = const char*;
using IMP = void*;
struct ObjcClass;
struct ObjcObject;

struct ObjcObject {
    ObjcClass* isa = nullptr;
    // Host-managed objects carry refcount/magic; guest subclasses follow isa layout.
};

// Whether the method cache has the answer for this receiver's class: a method looked up while its class is still in
// +initialize is not kept, and neither is one that follows from more than the isa.
bool lookup_is_cached(const ObjcObject* self, SEL sel);

// Selector-name hash for the method tables: heterogeneous lookup (find(const char*) / find(string_view)) without
// building a std::string per lookup, which allocated for every selector longer than 22 characters.
struct SelNameHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
using MethodTable = std::unordered_map<std::string, IMP, SelNameHash, std::equal_to<>>;
// A method of a storage class for objects without its storage (set_storage_class): `adapter` stands in for `own`.
struct ForeignMethod {
    IMP own = nullptr;
    IMP adapter = nullptr;
};

// An instance variable added at run time with class_addIvar (objc2's ClassBuilder, Rust's AccessKit in Godot).
// `alignment` is the log2 of the byte alignment, as objc/runtime.h asks; `offset` is from the start of the object.
struct ObjcIvar {
    const char* name = nullptr;
    const char* type = nullptr;
    ptrdiff_t offset = 0;
    size_t size = 0;
    uint8_t alignment = 0;
};

struct ObjcClass {
    ObjcClass* isa = nullptr;         // metaclass
    ObjcClass* superclass = nullptr;
    void* cache_buckets = nullptr;
    uint64_t cache_mask = 0;
    const char* name = nullptr;
    size_t instance_size = sizeof(ObjcObject);
    MethodTable methods;
    bool is_metaclass = false;
    // Index of this class in the per-thread object counters (objc_runtime.cpp, ThreadStats; 0 = none, the shared
    // atomics below are used). Set once when the class is created.
    uint32_t stats_index = 0;
    // Host-allocated instances (alloc_object): alive now, created so far, and -autorelease / objc_autorelease calls
    // that were NOT honoured because the class is not pool-managed (see set_pool_managed). Logged by
    // log_object_stats. Since the runtime audit O4 these shared atomics are only written on the legacy paths (see
    // set_legacy_paths) or for a class without a stats_index; otherwise each thread counts into its own block and
    // log_object_stats adds both up.
    std::atomic<int64_t> live{0};
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> autorelease_ignored{0};
    // true: an autoreleased instance is released when the thread's autorelease pool is popped (Cocoa semantics).
    // false: autorelease is a counted no-op, as before 0.1.96 -- the object keeps that reference for ever. Only
    // classes whose host code holds its references correctly (retains what it stores) are switched to true.
    std::atomic<bool> pool_managed{false};
    // For a class that is not pool-managed: an instance the game autoreleases becomes owed to the pool, as one a
    // convenience constructor made (autorelease_owed): released with the pool once a use that keeps no pointer vouched
    // for it, left as before otherwise. NSString, NSData, their mutable kinds and NSDictionary (set_owed_on_autorelease).
    std::atomic<bool> owed_on_autorelease{false};
    // Classes of the game's images (register_macho_objc_metadata): their own .cxx_construct / .cxx_destruct and
    // -dealloc (the compiler's C++ / ARC ivar constructors and destructors, the class's own clean-up), and whether
    // this class or one above it has any of them. Set once at registration, before any instance exists.
    IMP own_cxx_construct = nullptr;
    IMP own_cxx_destruct = nullptr;
    IMP own_dealloc = nullptr;
    // Its own +initialize, sent before the first message (run_initialize). `initializing` is under g_initialize_mtx.
    IMP own_initialize = nullptr;
    std::atomic<bool> needs_initialize{false};
    bool initializing = false;
    bool lifecycle_in_chain = false;
    // This class or one above it has its own .cxx_construct: run at every +alloc, life cycle switch or not.
    bool cxx_construct_in_chain = false;
    // A class of the game's images from this one up overrides +alloc / +allocWithZone: (Unreal's FApplePlatformObject
    // classes take their memory from the engine's allocator and free it in their own -dealloc). With the object life
    // cycle on, objc_alloc / +alloc / +new send them as objc4 does.
    bool custom_alloc = false;
    bool custom_alloc_with_zone = false;
    // A class of the runtime from this one up, NSObject aside, has a +alloc of its own: its instances are larger than an
    // isa or need constructing. objc_alloc, +new and class_createInstance send it, life cycle switch or not.
    bool host_alloc = false;
    bool from_game = false;  // registered from a game image (register_macho_objc_metadata)
    bool game_memory = false;  // its instances lie in memory of the game's own allocator (add_game_memory_root)
    bool dealloc_always = false;  // the last release sends -dealloc whatever the life cycle switch says (add_dealloc_root)
    // Programs written in Swift (set_raw_class_identity): the class object in the image, which is what the program sees
    // of this class; whether its objects count their references themselves (Swift's own do); a class made at run time
    // whose name is asked for when it is needed.
    void* raw = nullptr;
    bool own_count = false;
    bool name_pending = false;
    // True only between objc_allocateClassPair and objc_registerClassPair: the window in which class_addIvar is allowed.
    bool dynamic_unregistered = false;
    // Ivars added to a dynamic class before it is registered (class_addIvar). They follow the superclass's instance
    // size, in the order added, and are never changed once the class is in use. A deque: Ivar is a pointer to one.
    std::deque<ObjcIvar> ivars;
    // Class clusters (set_storage_class). A storage class has primitives, and an adapter for each of its other methods
    // that reads the storage. Of a program's class: whether it is a foreign one, for the state of the tables it was found in.
    bool made_by_program = false;  // objc_allocateClassPair
    std::vector<SEL> primitives;
    std::unordered_map<std::string, ForeignMethod, SelNameHash, std::equal_to<>> foreign_methods;
    std::atomic<uint64_t> foreign_state{0};
};

// Method cache statistics of objc_msgSend (slow-path lookups = cache misses, entries = cached (isa, SEL) pairs).
struct ImpCacheStats {
    uint64_t slow_lookups = 0;
    uint64_t entries = 0;
    uint64_t capacity = 0;
    uint64_t invalidations = 0;
};
ImpCacheStats imp_cache_stats();

struct ObjcSuper {
    ObjcObject* receiver = nullptr;
    ObjcClass* super_class = nullptr;
};

// Registers a host shim Objective-C class and its metaclass (e.g. NSObject, NSString, NSWindow, MTLDevice). A class there
// is already comes back as it is, with room for instance_size bytes if it had less: some names are registered early and
// bare, for the program's class references, and get what is behind them later.
ObjcClass* register_class(
    const char* name,
    ObjcClass* superclass,
    size_t instance_size = sizeof(ObjcObject));

// The class of a name nobody provides (AppKit's NSTouchBar ...), for a program that cannot start without one: below
// NSObject, without methods. A program that asks whether there is such a class at all (a weak import) hears no.
ObjcClass* register_placeholder_class(const char* name);

// An instance of `cls`, and of the runtime's classes below it, has at least `instance_size` bytes.
void widen_class(ObjcClass* cls, size_t instance_size);

void register_method(ObjcClass* cls, const char* sel_name, IMP imp);
void register_class_method(ObjcClass* cls, const char* sel_name, IMP imp);

// --- Class clusters: a program's own NSArray, NSString ... -----------------------------------------------------------
// The runtime's methods read an NSArray as the C++ structure they made it as. A program may bring a class of its own
// below NSArray that keeps its items elsewhere and answers only the cluster's primitive methods (-count and
// -objectAtIndex:): documented Foundation, rare in games, and what every array, string and dictionary of Swift's is.
// Such an object has none of that structure, and in Swift's case not even the room for it.
// set_storage_class: `cls` is a class whose methods read a structure, and these are the cluster's primitives. A class of the
// program below it that answers all of them itself is a foreign one; one that does not still has the structure
// (it inherits what reads it) and is treated as ever.
// set_foreign_method: what a foreign receiver gets in place of the method `own` of `cls`. Decided where a message's method
// is looked up, so it costs nothing where there is no such class: the look-up's result is cached by the receiver's class.
void set_storage_class(ObjcClass* cls, std::initializer_list<const char*> primitives);
void set_foreign_method(ObjcClass* cls, const char* sel_name, IMP own, IMP adapter);
// Whether `obj` is an instance of such a class. Asked wherever a container comes in as an argument, so first of all whether
// there is any: a flag, set for good when the first message to such an object has its method looked up (its -init), and
// from the start in a program with Swift's libraries, whose objects need no message to exist.
inline std::atomic<bool> g_foreign_seen{false};
inline bool foreign_seen() { return g_foreign_seen.load(std::memory_order_relaxed); }
bool is_foreign(const void* obj);
// Whether a class of the program, from obj's own up, has a method `sel` (not one it gets from the runtime's classes).
bool has_own_method(const void* obj, const char* sel);
// The runtime's own method behind `sel` for this object, whatever its classes below have; nullptr without one.
IMP storage_method(const void* obj, SEL sel);
// The method instances of `cls` answer `sel` with; nullptr without one.
IMP method_of_class(const ObjcClass* cls, SEL sel);

// True when `cls` is a class object the runtime created itself (register_class, the NSObject roots,
// objc_allocateClassPair). normalize_class() hands back a pointer it does not know unchanged (a raw class object of a
// guest image, a stale value); the class-chain walks ask this before they read `cls->methods`, so foreign memory is
// never read as a class. No Man's Sky 4.70 died exactly there (mac-experiment/recon/02-fault-2026-12-17.md).
bool is_host_class(const void* cls);

// Swift reads its classes itself: the class object of the image, with the method table behind it, is the type's metadata,
// an object's first word leads there, and types are told apart by that address. For a program with Swift's libraries the
// classes of all images therefore keep their own addresses towards the program: isa of an instance, class references,
// what objc_getClass, -class and class_getSuperclass answer. The runtime's functions take either pointer, as they always
// did (normalize_class). Off for every other program: class references are rewritten to the runtime's classes. Set
// before the first image is registered.
void set_raw_class_identity(bool on);
bool raw_class_identity();
// The pointer the program knows this class by: the image's class object in such a program, the class itself otherwise.
ObjcClass* guest_class(ObjcClass* cls);
// The runtime's class of a pointer the program gave (the opposite of guest_class).
ObjcClass* host_class(const void* cls);
// The class's name; one made at run time without a name gets it here (Swift's generic classes).
const char* class_name(ObjcClass* cls);
// objc_getClass: the runtime's classes and the images', then whoever has set a hook (Swift finds a type by its mangled
// name). As the program knows it; nullptr without a class.
ObjcClass* find_class_for_program(const char* name);

ObjcClass* lookup_class(const char* name);
// Classes of the game's images whose own instance methods include `sel` (not inherited), in name order.
std::vector<ObjcClass*> game_classes_implementing(const char* sel);
SEL register_selector(const char* name);
// Whether anything loaded so far names this selector (a program's code that sends it has it in its list).
bool selector_known(std::string_view name);

// Protocols. One is told by its name: every image of a program has its own copy of @protocol(X). A class of the game
// conforms to what its metadata lists; a class of the runtime to what add_protocols says, and one named Mlr<X>, the
// implementation of Metal's protocol X, to X and what X adopts, without being told of.
// `protocol`: a protocol_t of an image (what @protocol(X) is in the program).
void add_protocols(ObjcClass* cls, std::initializer_list<const char*> names);
bool class_conforms(const ObjcClass* cls, const void* protocol);
bool class_conforms_to(const ObjcClass* cls, const char* name);

// Allocates a host ObjC object backed by an arbitrary C++ subclass of ObjcObject.
ObjcObject* alloc_object(ObjcClass* cls, size_t size_bytes);
void retain_object(ObjcObject* obj);
// Retains a host object only while it still has a reference (the count is above 0); false once its last release has
// begun. For a side table that holds an object unretained: look it up under the table's lock (the dtor removes it
// under the same lock before the memory goes), then try_retain_object there.
bool try_retain_object(ObjcObject* obj);
void release_object(ObjcObject* obj);
// The (host) object is never destroyed, however often it is released: one that lives for the whole run, as libdispatch's
// global queues do. A release past the references that were taken is named in the log.
void make_immortal(ObjcObject* obj);
// What objc_release does with the object (objc_runtime.cpp rt_objc_release): an NSAutoreleasePool is drained, as
// -release does, before its object goes; anything else is release_object. For CFRelease of an Objective-C object,
// which on macOS sends it -release.
void release_as_objc_release(ObjcObject* obj);
// A __weak variable of the host's own (objc_storeWeak / objc_loadWeakRetained): `slot` starts as nullptr, stays at one
// address while it holds an object, and is set back to nullptr before its memory goes.
void* weak_store(void** slot, void* value);
void* weak_load_retained(void** slot);  // +1, or nullptr once the object's last reference is gone
int64_t retain_count(const ObjcObject* obj);
// Host objects only: `dtor` runs when the last reference is released, just before the memory is freed.
void set_object_dtor(ObjcObject* obj, void (*dtor)(ObjcObject*));
// objc_setAssociatedObject for host code (policy as in objc/runtime.h): a retained value is released when `obj` goes,
// before its destructor runs.
void set_associated_object(void* obj, const void* key, void* value, uintptr_t policy);

// A host object whose C++ part is really constructed and destroyed: alloc_object() returns calloc'ed memory, so
// without this the default member initializers never run and std::vector / std::string members are never freed.
// T's destructor runs when the last reference is released (it replaces set_object_dtor for the object).
template <typename T, typename... Args>
T* make_object(ObjcClass* cls, Args&&... args) {
    static_assert(std::is_base_of_v<ObjcObject, T>, "make_object<T>: T must derive from ObjcObject");
    ObjcObject* raw = alloc_object(cls, sizeof(T));
    ObjcClass* isa = raw->isa;
    T* obj = new (raw) T(std::forward<Args>(args)...);
    obj->isa = isa;
    set_object_dtor(obj, +[](ObjcObject* o) { static_cast<T*>(o)->~T(); });
    return obj;
}

// The instances of `cls` are C++ objects of type T, also those the program makes itself: the class has T's size, +alloc and
// +allocWithZone: construct a T, and with them everything that allocates (ObjcClass::host_alloc). A class whose methods
// read their receiver as a structure needs this or its size at register_class: an NSAttributedString the program had made
// with objc_alloc was 8 bytes long, and -initWithString:attributes: wrote its text over the header of the heap block
// behind it (NBA 2K26, up to 0.6.42).
template <typename T>
void set_object_type(ObjcClass* cls) {
    if (!cls) return;
    widen_class(cls, sizeof(T));
    register_class_method(cls, "alloc", ::machlator::x86::host_fn(+[](ObjcClass* c, SEL) -> void* { return make_object<T>(c); }));
    register_class_method(cls, "allocWithZone:",
                          ::machlator::x86::host_fn(+[](ObjcClass* c, SEL, void*) -> void* { return make_object<T>(c); }));
}

// --- Autorelease pools --------------------------------------------------------------------------------------------
// Per-thread pool stack with objc4 semantics: objc_autoreleasePoolPush / Pop, NSAutoreleasePool (init = push,
// release / drain = pop) and -autorelease. An object autoreleased on a thread with no pool is released when the
// thread exits (objc4 does the same). Only instances of pool-managed classes take part (ObjcClass::pool_managed).
void* autorelease_pool_push();
void autorelease_pool_pop(void* token);
ObjcObject* autorelease_object(ObjcObject* obj);  // returns obj
// objc_retainAutorelease of the game: the pool gives back the very reference this call takes, so the pair changes
// nothing for whoever else holds the object, also where an autorelease alone is not honoured. Clang writes it in front
// of every use of an inner pointer (-UTF8String): Unity 6 did 4400 of them a second on its debug group names, and each
// left one reference for good (0.3.75). On a thread with no pool open it is as before. `ra`: see autorelease_object.
ObjcObject* retain_autorelease(ObjcObject* obj, const void* ra);
// An object of a class that is not pool-managed, handed to the game at +0 by a convenience constructor: its one
// reference is released when the pool that is innermost now closes, but only if a use that keeps no pointer to it
// vouched for it in the meantime (vouch_unkept). Otherwise it stays, as every such object did before 0.3.65. Nothing
// happens on a thread with no pool open, with autorelease off or on the legacy paths. Returns obj.
ObjcObject* autorelease_owed(ObjcObject* obj);
// Called by a host method that reads `obj` and keeps no pointer to it (-setLabel: on a Metal object, -[NSData bytes]). Any
// pointer.
void vouch_unkept(void* obj);
// Called where host code stores `obj` by plain pointer, without a reference of its own: it is not released by its pool.
void keep_owed(void* obj);
// For a getter of ours that builds its answer with such a constructor: on macOS that answer lives as long as the
// object it was asked of, so it is not for a pool to release.
inline void* kept(void* obj) {
    keep_owed(obj);
    return obj;
}
// A number, array or dictionary a literal of the game made (@(1.0f), @[...], @{...}): its factory method hands it out
// with one reference too many, because much of the host code that such objects are given to keeps them by plain pointer
// and nothing says when the last use is over. mark_factory_ref notes that the reference is there; a host method that has
// read the object, keeps nothing of it and knows its caller holds a reference of its own gives it back with
// drop_factory_ref (nothing happens without the mark, or when the mark's reference is the only one).
void mark_factory_ref(ObjcObject* obj);
void drop_factory_ref(void* obj);
// A method body for -setX:(id) methods that do nothing but may be given such an object: vouch_unkept(arg).
void unkept_arg_method(void* self, SEL op, void* arg);
class AutoreleasePoolScope {
public:
    AutoreleasePoolScope() : token_(autorelease_pool_push()) {}
    ~AutoreleasePoolScope() { autorelease_pool_pop(token_); }
    AutoreleasePoolScope(const AutoreleasePoolScope&) = delete;
    AutoreleasePoolScope& operator=(const AutoreleasePoolScope&) = delete;

private:
    void* token_;
};
// --- Object life cycle of the game's classes (0.1.74) -------------------------------------------------------------
// Instances of classes from the game's images get what objc4 gives them: their classes' .cxx_construct (root first)
// at +alloc, and at the last release -dealloc (the game's own; NSObject's is empty here) followed by .cxx_destruct
// (leaf first), which releases ARC ivars and destroys C++ ivars. Before 0.1.74 none of it ran: every ivar such an
// object held (UE's CommandBufferFenceImpl -> NSCondition, ~15 per frame in Stray) lived for ever.
// The switch (off by default since 0.1.77) covers -dealloc and .cxx_destruct. The constructors run whatever it says
// (0.3.30): a C++ ivar left all zero breaks the object at its first use (Unity's movie resource loader signals a
// semaphore its constructor makes: Paralives crashed on a null one). What they make is not destroyed with the switch off.
void set_object_lifecycle(bool on);
bool object_lifecycle();
// A program built with ARC that has no allocator of its own (0.5.69; nxnative's dmhost): the reference counts of its
// objects are the compiler's and the only thing that frees anything, so all of them have to be honoured. On:
//  - the life cycle above, for every class of its images;
//  - whatever it autoreleases is released with the pool, of any class: the compiler gives away a reference it has taken
//    itself (a function that returns an object at +0 does that with every call: Mario Kart 8's texture heaps got 43
//    references a frame that nobody ever gave back);
//  - a container it asks a factory for (+array, +dictionary, +set, -allValues ...) is the pool's (autorelease_made).
// What host code autoreleases goes by the class as before (pool_managed): there a plain pointer may be left.
// Call before its images are registered.
void set_arc_program(bool on);
bool arc_program();
// For a factory of ours that made `obj` for this very call and keeps no pointer to it: released with the pool in an ARC
// program (set_arc_program), as autorelease_object says otherwise. Returns obj.
ObjcObject* autorelease_made(ObjcObject* obj);
// The same for what else our factories make for the call: data, the contents of a file or a folder, the tree out of a JSON
// text, a string made of another one. Up to 0.5.82 each kept its one reference for good (Hogwarts Legacy, 2026-12-23: 2.1
// million objects after five minutes, most of them the trees that describe its shaders). A switch of its own, because host
// code that kept one of them by plain pointer would only now be left with a dead one. On unless told otherwise, and only
// in an ARC program: in any other autorelease_fresh is autorelease_object.
void set_fresh_objects_freed(bool on);
bool fresh_objects_freed();
ObjcObject* autorelease_fresh(ObjcObject* obj);

// --- Objects in memory of the game's own allocator (0.5.28) ---------------------------------------------------------
// An engine may place the instances of its classes itself: Unreal's FApplePlatformObject takes memory from the engine's
// allocator in +allocWithZone:, makes the object there with objc_constructInstance, and gives the memory back in its
// -dealloc after objc_destructInstance. Until 0.5.27 +alloc made these objects in the runtime's memory and their
// -dealloc was never sent (the life cycle switch above is off). Unreal counts the memory of its textures down in such a
// -dealloc (FMetalDeferredStats, made by every texture's destructor), so its texture streamer saw the budget fill up
// with textures that were long gone and dropped the ones in use to their smallest levels (Dead Island 2, logs of
// 2026-12-20).
// The classes of the game derived from the named root that have an +alloc / +allocWithZone: of their own get what objc4
// gives them, whatever the switch says: that +alloc is sent, retain / release / autorelease count, the last release sends
// -dealloc, objc_destructInstance runs the destructors. Call before the game's images are registered.
void add_game_memory_root(const char* class_name);
// For the registration and the tests: instances of `cls` are such objects. Before any instance exists.
void mark_game_memory_class(ObjcClass* cls);

// Classes of a game whose -dealloc its program cannot do without: the named root and the game's classes derived from it. The
// last release of an object of theirs sends -dealloc and runs the destructors, whatever the switch says. Only objects in the
// runtime's memory: a class with an +alloc / +allocWithZone: of its own is left out, for its -dealloc gives the memory to the
// game's allocator, which does not know it. Call before the game's images are registered.
void add_dealloc_root(const char* class_name);
// For the registration and the tests; false for a class that is left out. Before any instance exists.
bool mark_dealloc_class(ObjcClass* cls);

// --- Frame autorelease pool (0.1.74; switched on by an engine module) ----------------------------------------------
// A thread that presents frames gets a pool of the runtime's own, nested in the game's pools and renewed after each
// frame it presents, at the first moment no pool of the game is open above it. It releases what the game's outer
// pool of that thread would only release at thread exit (Metal objects returned at +0 that the runtime autoreleases:
// encoders, descriptors, dates; Stray kept ~140 more of them a second). Never a pool of the game is popped.
void set_frame_pools(bool on);
void autorelease_frame_presented();  // the calling thread presented a frame

// --- Autorelease checkpoint (workaround for a game bug, docs/workarounds.md) -------------------------------------
// The game's frame-generation present thread (vm 0x103a96518) sends -nextDrawable, -commandBuffer and
// -blitCommandEncoder in a loop without ever opening an autorelease pool, so on a pool-less thread every one of those
// +0 objects stayed alive until the thread exits (never). The Cyberpunk 2077 profile arms a checkpoint at the
// loop's end-of-iteration std::mutex::lock call (return address vm 0x103a969c0) after checking the instruction bytes
// there; the libc++ bridge's mutex lock calls autorelease_checkpoint with its return address. On a hit with no pool
// open, the objects that thread autoreleased since the previous hit are released, like an @autoreleasepool around
// each iteration would.
extern std::atomic<uintptr_t> g_autorelease_checkpoint_ra;  // 0 = not armed
void autorelease_checkpoint_hit();
inline void autorelease_checkpoint(const void* return_address) {
    const uintptr_t ra = g_autorelease_checkpoint_ra.load(std::memory_order_relaxed);
    if (ra != 0 && reinterpret_cast<uintptr_t>(return_address) == ra) autorelease_checkpoint_hit();
}

// --- A/B switch for the runtime audit items O4 and O10 (docs/runtime-audit.md) ----------------------------------
// false (the default) = the new paths: lock-free raw-class map in normalize_class, per-thread object / autorelease
// counters, a per-thread free list of NSAutoreleasePool objects, -isKindOfClass: / objc_opt_isKindOfClass without
// g_objc_mtx, a lookup cache for objc_msgSendSuper2, and the objc_autoreleaseReturnValue ->
// objc_retainAutoreleasedReturnValue hand-off (the `mov x29, x29` return-value handshake).
// true = the paths as they were before (shared_mutex, shared atomics, calloc'ed pools, mutex, no handshake).
// Call it once at startup, before the game runs; it logs one "ObjC runtime paths" line with the mode. Without a
// call, register_objc_runtime logs the default.
void set_legacy_paths(bool legacy);
bool legacy_paths();

// Diagnostic switch (marker file machlator_no_autorelease): false = every autorelease is a no-op again.
void set_autorelease_enabled(bool enabled);
bool autorelease_enabled();
void set_pool_managed(ObjcClass* cls, bool managed);
void set_owed_on_autorelease(ObjcClass* cls, bool on);  // see ObjcClass::owed_on_autorelease
// Marks every registered class whose name starts with one of `prefixes`; returns how many were marked.
size_t set_pool_managed_by_prefix(std::initializer_list<const char*> prefixes);
// One "ObjC objects" log line: live / created-per-frame counts of the busiest classes, autorelease pool activity,
// and the classes whose autoreleases were ignored; then one "ObjC paths" line: the O4 / O10 fast paths
// (NSAutoreleasePool objects reused, objc_msgSendSuper2 cache, isKindOfClass, return-value handshake).
// `frames` = frames presented in the window.
void log_object_stats(double secs, uint64_t frames);

// Context for log lines elsewhere in the runtime. game_vm_address: the game vm address of a host address inside the
// main executable, 0 outside it (or before register_macho_objc_metadata). object_class: the host class of an object
// (guest classes mapped to their host ObjcClass), nullptr for nil or a pointer that cannot be an object.
uint64_t game_vm_address(const void* host_addr);
const ObjcClass* object_class(const void* obj);

// Parses __objc_classlist and patches __objc_selrefs / __objc_imageinfo on a loaded Mach-O image. For the main
// executable it also records the image range (call sites in log lines are given as game vm addresses) and arms the
// autorelease checkpoint above.
void register_macho_objc_metadata(const loader::LoadedImage& img);
// Called with the array literals (@[...] of constants) of every image registered from then on: the objects of its
// __objc_arrayobj section, 24 bytes each {isa = NSConstantArray, count, objects}.
void set_constant_array_hook(void (*fn)(void* first, size_t count));
// The same for dictionary literals (@{...} of constants): __objc_dictobj, 40 bytes each {isa = NSConstantDictionary,
// options, count, keys, objects}.
void set_constant_dictionary_hook(void (*fn)(void* first, size_t count));
// Sends the +load of the classes and categories registered since the last call. Once the images' import stubs are
// executable, before their static initializers.
void run_pending_loads();

// Registers all 32 libobjc.A.dylib symbols (and NSObject class/metaclass) into SymbolResolver.
void register_objc_runtime(loader::SymbolResolver& resolver);

// Native ARM64 dispatchers
extern "C" void* mlr_objc_msgSend(void* self, SEL op, ...);
extern "C" void* mlr_objc_msgSendSuper2(ObjcSuper* sup, SEL op, ...);
extern "C" void* mlr_objc_msgSendSuper(ObjcSuper* sup, SEL op, ...);  // search starts at sup->super_class itself

// Gives the three block isa words (_NSConcreteStackBlock, ...) Objective-C classes with -retain / -release / -copy,
// so a block answers messages and class_getMethodImplementation like an object. Called by an engine module whose
// games treat blocks as objects (Unreal Engine 4); other games keep the behaviour they were tested with.
void register_block_classes();

}  // namespace machlator::objc

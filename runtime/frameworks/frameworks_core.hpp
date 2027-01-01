#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../loader/symbol_resolver.hpp"

namespace machlator::objc {
struct ObjcObject;
}

namespace machlator::frameworks {

struct DisplayConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    float refresh_hz = 60.0f;
    float scale_factor = 1.0f;
};

void set_display_config(const DisplayConfig& cfg);
// The size of the picture the game presents, whenever it changes (the present path tells it): whether the game follows
// a screen that changed its size (request_display_resize).
void note_picture_size(uint32_t width, uint32_t height);
// Where that picture is on the surface, in parts of the surface: its left and top edge, its width and height. Bars make it
// smaller than the surface, "full screen" with cut edges larger. The pointer's positions below are given in parts of the
// surface too and are taken through this one.
void note_picture_place(float x, float y, float w, float h);
// The screen the game sees (NSScreen / NSWindow / CGDisplay); CAMetalLayer drawables default to this size.
DisplayConfig get_display_config();
// The place where an IOSurface keeps the texture made over one of its planes (a reference of its own, given back with the
// surface); null when `surface` is none of ours or has no such plane.
objc::ObjcObject** io_surface_texture(void* surface, uint64_t plane);
// The same for the picture OpenGL shows of it (metal::SurfacePicture; empty until OpenGL asks for one).
std::shared_ptr<void>* io_surface_picture(void* surface, uint64_t plane);
// A plane's memory for the CPU. False when there is no such surface or plane.
struct SurfaceBytes {
    const uint8_t* at = nullptr;
    size_t width = 0, height = 0, row_bytes = 0, element_bytes = 0;
};
bool io_surface_bytes(void* surface, uint64_t plane, SurfaceBytes& out);
// The refresh rate the game is told (NSScreen, CGDisplayMode, CVDisplayLink); 60 without a call. Before the game starts.
void set_screen_rate(float hz);
// The interval between the panel's refreshes as the system reports them, ns; 0 when none was seen lately. They are
// watched while a CVDisplayLink of the game runs (darwin_compat_shims.cpp).
int64_t panel_refresh_period_ns();
// The calling thread is in the callback of a CVDisplayLink.
bool on_display_link_thread();
// Unity's player starts its frames from a repeating NSTimer of the main run loop and shows them from the display link's
// callback: waiting in nextDrawable holds the picture back, not the game, which goes on drawing frames nobody sees
// (Valheim, limit 30: 30 shown, 53 drawn, the GPU at 99 %). Holds that timer to one frame per period_ns (0 = not held).
// False when the game has no such timer: its frames have to be held where it takes the drawable.
bool hold_frame_timer(int64_t period_ns);
// The phone screen's HDR capabilities (android.view.Display.HdrCapabilities): `hdr_types` bit (type - 1) per
// supported type (1 Dolby Vision, 2 HDR10, 3 HLG, 4 HDR10+), luminances in nits. Sent by the launcher before the run.
void set_display_hdr(uint32_t hdr_types, float max_nits, float max_avg_nits, float min_nits);
// What set_display_hdr stored; false when the launcher sent nothing.
bool get_display_hdr(uint32_t& hdr_types, float& max_nits, float& max_avg_nits, float& min_nits);
// NSScreen maximum(Potential)ExtendedDynamicRangeColorComponentValue (1.0 = SDR only, the default). The runner sets
// peak nits / SDR white only when HDR output is possible (gfx::metal::set_hdr_output). Before the game starts.
void set_screen_edr(float edr);
// Transfer function of a CGColorSpaceRef made by CGColorSpaceCreateWithName (CAMetalLayer colorspace): which encoding
// the game's frame holds. Unknown: not one of ours (DeviceRGB, a null colour space): presented as before.
enum class CgTransfer : uint8_t { Unknown, Srgb, ExtendedLinear, Pq, Hlg, Other };
CgTransfer cg_colorspace_transfer(const void* cs);
const char* cg_transfer_name(CgTransfer t);
void set_app_paths(const std::string& bundle_dir, const std::string& docs_dir);
// What the game is told about itself: -[NSBundle bundleIdentifier], and the executable's file name
// (-[NSBundle executablePath], NSProcessInfo, getprogname). Set by the runner before the frameworks are registered.
void set_app_identity(const std::string& bundle_id, const std::string& executable_name);
const std::string& app_executable_name();
const std::string& app_bundle_id();  // CFBundleIdentifier the game is told (set_app_identity)
void set_run_loop_max_ms(uint64_t max_ms);
// The player ends the game: it is asked to end as by Cmd+Q on a Mac, on its main thread (any thread may call this).
void request_app_quit();
// 0: not asked, 1: asked, 2: the game saved what it wanted and may be ended.
int app_quit_state();
// Android activity resumed (true) / paused (false) -> the game window becomes / resigns key
// (windowDidBecomeKey: / windowDidResignKey: + occlusion), delivered on the main run loop thread.
void set_app_focused(bool focused);
// The screen the game sees changes its size while the game runs (in-game "widescreen" switch; any thread). Applied
// on the main run loop, followed by NSApplicationDidChangeScreenParametersNotification and windowDidResize: /
// windowDidChangeScreen: on the key window. Whether the game then resizes its drawable is up to the game.
void request_display_resize(uint32_t width, uint32_t height);

// Virtual gamepad (Android on-screen controller -> GameController.framework emulation).
// The game sees one connected GCController with an extendedGamepad profile.
enum VirtualGamepadButton : uint32_t {
    kVgpA = 0, kVgpB, kVgpX, kVgpY,
    kVgpLeftShoulder, kVgpRightShoulder,
    kVgpLeftThumbstickButton, kVgpRightThumbstickButton,
    kVgpDpadUp, kVgpDpadDown, kVgpDpadLeft, kVgpDpadRight,
    kVgpMenu, kVgpOptions, kVgpHome,
    kVgpButtonCount
};
struct VirtualGamepadState {
    uint32_t buttons = 0;         // bit (1u << VirtualGamepadButton)
    float lx = 0.0f, ly = 0.0f;   // left stick, -1..1, +y = up (GameController convention)
    float rx = 0.0f, ry = 0.0f;   // right stick
    float lt = 0.0f, rt = 0.0f;   // triggers, 0..1
};
// Thread-safe; value-changed handlers fire later on the game's main run loop thread.
void set_virtual_gamepad_state(const VirtualGamepadState& st);
// The state last set (any thread): what the player holds now, whether or not the game has read it yet. Used by the
// game frame generation (metal_runtime_mtlfx.inl), which must not continue a camera turn the player has let go of.
VirtualGamepadState current_virtual_gamepad_state();
// The player used the mouse or a finger after the controller (newest_input.hpp). Any thread.
bool pointer_is_newest_input();
// A press of a mouse button stays in the queue, with everything behind it, while `waits` says so (asked each time the game looks
// for events, with the time since the press): for a game that is still changing over to the pointer. One such function, null = none.
void set_click_waits(bool (*waits)(int64_t waited_ms));

// What an engine module tells the frameworks about its engine, from an image hook (engine_module.hpp) when its library is
// mapped, before the game's first frame. The core knows no engine's names.
// A repeating NSTimer with this selector starts the game's frames (the frame limit and the panel's pace hold it).
void add_frame_timer_selector(const char* selector);
// NSUserDefaults keys that start with this are not kept between runs (a window size the launcher sets at every start).
void add_unkept_defaults_prefix(const char* prefix);
// The value of a key of NSUserDefaults for this run, over what the program has registered or stored (text, as an argument
// "-Key value" would give it).
void set_run_default(const char* key, const char* value);
// A pad whose value-changed handlers wait for a player index the game never sets (a plugin that has the setter and never
// calls it) becomes this player; -1 (the default): the input is held until the game assigns one.
void set_unassigned_pad_player(int player);

// Mouse and keyboard (the Android touch scheme, docs/touch_controls.md) -> AppKit events. The game pumps them itself
// (-nextEventMatchingMask: then -sendEvent:, 0x104eb974c) and its GameView reads deltaX / deltaY (camera),
// locationInWindow (menu cursor), scrollingDeltaX / Y, keyCode and modifierFlags. All calls are thread-safe; the
// events reach the game on its main thread.
// kMouseOther is the middle button; the two side buttons of a connected mouse follow it (NSEvent buttonNumber 3 and 4).
enum MouseButton : int { kMouseLeft = 0, kMouseRight = 1, kMouseOther = 2, kMouseButtonCount = 5 };
// Relative motion in view points, +dy = down (NSEvent deltaY). Moves the cursor too while the game has not locked it.
void push_mouse_move_relative(float dx, float dy);
// Cursor to a point of the game view: 0..1, origin top-left (Android); sent as a mouse move with that delta.
void push_mouse_move_absolute(float nx, float ny);
// The mouse mode's pointer: its place (0..1, origin top-left) and how far the mouse itself went, in parts of the view
// (+dny = down). At an edge the pointer stays and the mouse goes on: macOS keeps sending the motion then, and a game that
// turns its camera by it goes on turning.
void push_mouse_pointer(float nx, float ny, float dnx, float dny);
// The game moved the free cursor itself (CGWarpMouseCursorPosition) since the last call: where to, 0..1 from the top left.
bool take_cursor_warp(float& nx, float& ny);
void push_mouse_button(int button, bool down);
// Wheel: +dy = scroll up (NSEvent scrollingDeltaY).
void push_mouse_scroll(float dx, float dy);
// macOS virtual key code (kVK_*). Shift / Control / Option / Command / Caps Lock become flagsChanged: events.
// A connected keyboard also says which character the key types in the phone's layout (0: the US layout's), and whether
// this "down" is the key's repetition while it is held (-[NSEvent isARepeat]).
void push_key(uint16_t mac_key_code, bool down, uint32_t character = 0, bool repeat = false);
bool key_held(uint16_t mac_key_code);
// Text typed on the Android keyboard (UTF-8, any script): one key press per character carrying it as -characters,
// so a text field gets it through NSTextInputContext (-insertText:) or the key event, as from a Mac keyboard.
void push_text(const std::string& utf8);
// What the game did with the cursor last: kCursorUnknown (no CGAssociateMouseAndMouseCursorPosition call yet),
// kCursorFree (menus: the cursor follows the mouse) or kCursorLocked (gameplay: the mouse turns the camera).
enum CursorMode : int { kCursorUnknown = 0, kCursorFree = 1, kCursorLocked = 2 };
int cursor_mode();
// The game hid the system pointer (it draws its own, or none): +[NSCursor hide] / +unhide and CGDisplayHideCursor /
// CGDisplayShowCursor nest and share one count, as on macOS. The phone's pointer of the mouse mode fades then.
void cursor_hide();
void cursor_unhide();
bool cursor_hidden();

// The rumble motors for CoreHaptics (core_haptics.cpp): run the left and the right handle's motor at `left` / `right`
// 0..255 for `duration_ms`, replacing what runs; both 0 = stop. The Android side picks the actuator: the motors of the
// controller in use, or the phone's vibrator (the stronger side). Any thread (the haptics mixer's). Set by the Android
// side before the game starts and when controllers come and go; nullptr = nothing can vibrate, and the virtual
// controller then has no haptics (-[GCController haptics] nil).
using HapticsSink = void (*)(int left, int right, int duration_ms);
void set_haptics_sink(HapticsSink sink);
// -[NSWorkspace openURL:] with an http / https link: the Android side opens it in the phone's browser (the game goes to
// the background like any app the player leaves, and goes on when they come back). true = handed over. Any thread.
// Set before the game starts; nullptr (the default) = links are not opened and the game is told NO.
using OpenUrlSink = bool (*)(const char* url);
void set_open_url_sink(OpenUrlSink sink);
// A window of AppKit controls the game shows before its picture (a launcher's options, an updater's sign-in): the
// Android side draws it as a form over the game's surface and sends back what the player does there. `json` is
// {"title","w","h","items":[{"id","k",...}]} with positions from the top left in the window's points, "" when no such
// window is on screen. Called on the game's main thread; nullptr (the default) = such windows are not shown.
using UiFormSink = void (*)(const char* json);
void set_ui_form_sink(UiFormSink sink);
// Whether such windows are shown (a sink is set).
bool ui_forms_shown();
// What the player did in the form: kind 1 click, 2 text typed, 3 text entered (Return), 4 an item chosen (number = its
// index), 5 a slider moved (number = its value), 6 a slider let go. Any thread; acted on in the game's main thread.
void ui_form_event(int id, int kind, const char* text, double number);
// NSOpenPanel: the Android side shows the system's own picker and answers with file_panel_answer(id, ...), once.
struct FilePanelRequest {
    int id = 0;
    bool files = true, folders = false, multiple = false;  // -canChooseFiles, -canChooseDirectories, -allowsMultipleSelection
    std::string text;                                       // what the program asks for (-message, else -title), or ""
    std::string start;                                      // the folder to open first (-directoryURL), or ""
};
// true = the panel is shown and an answer will come. Called on the thread that shows it, the game's main one as a rule.
// Set before the game starts; nullptr (the default) = there is no picker and every panel answers "cancelled" at once.
using FilePanelSink = bool (*)(const FilePanelRequest& request);
void set_file_panel_sink(FilePanelSink sink);
// What the player chose, as paths the game can open; none = cancelled. `note` goes to the log. Any thread.
void file_panel_answer(int id, std::vector<std::string> paths, const std::string& note);
// An NSAlert with a text field in it, a program's "type a name": the Android side shows a dialog with a field and answers
// with text_prompt_answer(id, ...), once.
struct TextPromptRequest {
    int id = 0;
    std::string title, message;        // -messageText, -informativeText
    std::string text, hint;            // what the field holds, and shows while it is empty
    bool secure = false;               // NSSecureTextField
    std::vector<std::string> buttons;  // in the order added, at least one
};
// true = the dialog is shown and an answer will come. Set before the game starts; nullptr (the default) = no alert is shown.
using TextPromptSink = bool (*)(const TextPromptRequest& request);
void set_text_prompt_sink(TextPromptSink sink);
// The button the player chose (its index) and the field's text. Any thread.
void text_prompt_answer(int id, int button, const std::string& text);
// The game's .app folder (set_app_paths).
const std::string& app_bundle_dir();
// GCDeviceHaptics, CHHapticEngine, CHHapticPattern, CHHapticEvent, the parameters and pattern players, played on the
// sink. Registered with the compat shims (games without a profile), after register_framework_shims.
void register_core_haptics(loader::SymbolResolver& resolver);
// The sink set_haptics_sink stored (nullptr: nothing can vibrate). Any thread.
HapticsSink haptics_sink();

// IOKit HID (iokit_hid.cpp): the virtual gamepad as a USB HID game pad (Xbox 360 wired controller layout) for games
// that look for controllers with IOHIDManager (Unity's player, Rewired). Also registers the CFSet functions
// IOHIDManagerCopyDevices' answer needs. Registered with the compat shims.
void register_iokit_hid(loader::SymbolResolver& resolver);
void register_video_toolbox(loader::SymbolResolver& resolver);  // video_toolbox.cpp
// Every virtual gamepad state (set_virtual_gamepad_state passes it on): element values, queues, callbacks.
void hid_gamepad_feed(const VirtualGamepadState& st);
// The player has a controller: a real one is connected, or the layout on the screen is a gamepad. Told by the Android
// side, before the game starts and at every change. Any thread.
void set_gamepad_present(bool present);
bool gamepad_present();
// What an engine module adds for the input library of its games; both may be nullptr. `pad_from_start(caller)`: the code
// at `caller` opens a HID manager that looks for controllers; true = a controller that is present is shown at once, not
// with the player's first press. `values_taken(cb)`: the game's queue callback `cb` has just run, on this thread.
void set_hid_game_hooks(bool (*pad_from_start)(const void* caller), void (*values_taken)(const void* cb));
// The HID pad for a Windows game converted to a Mac build. Its buttons and axes are listed in the order of an XInput pad on
// Windows, not in that of the 360Controller driver (a game numbers them by their place in the list; hid_pad_layout.hpp has
// both). And it is shown whether or not GameController has been asked for the pad: such a game does not know GameController,
// what asks is something the converter added. Before the pad is first shown; later it changes nothing.
void set_hid_pad_as_on_windows();
// Whether the game has read the virtual controller through GameController (-extendedGamepad, -physicalInputProfile,
// -capture): the HID pad is then not shown, or every press would reach the game twice.
bool gc_gamepad_read_by_game();
// The same by a way outside GameController (Steam Input, steam_input.cpp).
void note_gamepad_read_by_game();
// The virtual pad for a caller that asks for it when it likes (steam_input.cpp), short presses held as for the other two;
// `used`: the player has touched it at least once since the start. Any thread.
VirtualGamepadState polled_gamepad_state(int64_t now_ns, bool& used);
// Whether a loaded image of the game (main executable, dylib, bundle) has `needle` in its path (darwin_compat_shims).
bool guest_image_loaded(const char* needle);
// The HID pad's io_service_t (IOHIDDeviceGetService): an IORegistry entry of the compat shims' registry, whose
// properties are the device's (hid_service_properties: a new dictionary, +1; nullptr until the pad is attached).
inline constexpr uint32_t kHidPadService = 0x5004;
void* hid_service_properties();
// Whether that service is one a matching dictionary asks for (false until the pad is attached).
bool hid_pad_service_matches(const void* matching);
// CFGetTypeID of the instances of a host class registered here (IOHID objects, CFSet); 0 = none registered.
void register_cf_type_id(const void* cls, uint64_t type_id);
uint64_t registered_cf_type_id(const void* obj);

// --- CoreFoundation object helpers (also used by frameworks_ext.cpp) ---------------------------------------------
// String objects are host NSStrings (UTF-8 inside) and constant CFStrings in Apple's layout (8-bit or UTF-16, the
// game's __cfstring literals and the runtime's own constants). CFString counts lengths and ranges in UTF-16 units.
std::u16string utf8_to_utf16(std::string_view utf8);       // invalid bytes become U+FFFD
std::string utf16_to_utf8(const char16_t* units, size_t n);  // unpaired surrogates become U+FFFD
// kCFStringEncodingMacRoman (0), the encoding CFStringGetSystemEncoding names. One exception to it, both ways: an absolute
// path stays UTF-8. Programs hand a path to open() in the system's encoding; on a Mac that works because a game's folder
// has an ASCII name, here the player's folder may have any, and Android's file names are UTF-8 bytes.
std::string mac_roman_to_utf8(std::string_view bytes);
int mac_roman_byte(char16_t unit);  // -1: MacRoman has no such character
bool mac_roman_keeps_utf8(std::string_view utf8);  // the exception above
bool cf_is_string(const void* obj);
// Contents of a string object; "" for nil and for any other object (logged once per class).
std::string cf_string_utf8(const void* s);
std::u16string cf_string_utf16(const void* s);
// cf_string_utf8 without the copy where the object holds the bytes itself; `made` keeps them where it does not (a UTF-16
// literal). For a call that only looks: the bytes are the string's own.
std::string_view cf_string_view(const void* s, std::string& made);
// The unit at `i` of cf_string_utf16, 0 past the end.
uint16_t cf_string_unit(const void* s, uint64_t i);
// An NSDate (NSDateObj in the .cpp files: the object header, then one double) holds seconds since 2001-01-01 UTC. Until
// 0.3.8 it held seconds from the moment it was made, and a date kept for a while meant another moment.
inline constexpr double kReferenceDateUnix = 978307200.0;
double reference_date_now();
void* cf_make_string(const std::string& utf8);  // new host NSString, +1
// What the NSDictionary / CFDictionary shims store `key` under: a string's contents, any other object by identity
// (Foundation would use -isEqual: / -hash; the game's keys are strings, others are logged once per class).
std::string cf_dictionary_key(const void* key);  // numbers by value
// The first character tells the kinds of stored keys apart: '\x01' an object by its address, '\x02' a number, '\x03' a
// bare key (CfKeys::kPlain), '\x04' the bytes of an NSData, '\x05' an object of a class that says itself what its
// instances are compared by (set_key_contents); anything else is a string.
inline bool cf_key_is_string(const std::string& k) { return k.empty() || static_cast<unsigned char>(k[0]) > 5; }
// Keys that cannot be made again from the text: the dictionary holds the object (DictStore::hold_key).
inline bool cf_key_needs_object(const std::string& k) { return !k.empty() && (k[0] == '\x01' || k[0] == '\x05'); }
// What an object that compares by its contents (-isEqual:) is stored under: a string, a number, data, an instance of a
// class told of with set_key_contents. False: it compares by identity.
bool cf_value_key(const void* key, std::string* text);
// Instances of `cls` are equal when contents(obj) is. A dictionary keeps a copy of such a key (-copy), as Foundation does.
void set_key_contents(const void* cls, std::string (*contents)(const void* obj));
// The reference a dictionary has on a key object: the object itself, a copy of one that compares by contents. +1.
void* dict_key_hold(void* key, const std::string& text);
void dict_key_retain(void* key);
void dict_key_release(void* key);
// What a CFDictionary's keys are: objects, or (made without key callbacks) bare numbers and addresses.
enum class CfKeys : uint8_t { kObjects = 0, kUndecided, kPlain };
// The same for looking up / putting a key of `dict`. cf_plain_key_value gives a bare key back from its text (false: the
// text of an object's key).
std::string cf_key_in(const void* dict, const void* key);
std::string cf_key_to_put(void* dict, const void* key);
bool cf_plain_key_value(const std::string& text, void** out);
// What a dictionary object holds: the map behind one pointer, none while it is empty. An object {isa, this, bool} then
// fits into a constant @{...} literal of a game's image (40 bytes), which is rewritten in place to it as the image is
// loaded (NSConstantDictionary). Zero-filled memory is a valid empty one.
// The key objects the text does not replace are held beside the map (hold_key), as Foundation's dictionaries hold their
// keys: up to 0.5.63 they were not, and an object made later at the address of a released key found that key's value.
class DictStore {
public:
    using Map = std::unordered_map<std::string, void*>;
    using iterator = Map::iterator;
    using const_iterator = Map::const_iterator;
    DictStore() = default;
    DictStore(const DictStore& o) : body_(copy_of(o.body_)) {}
    DictStore(DictStore&& o) noexcept : body_(o.body_) { o.body_ = nullptr; }
    ~DictStore() {
        Body* const b = body_;
        body_ = nullptr;
        drop(b);
    }
    DictStore& operator=(const DictStore& o) {
        if (this != &o) replace(copy_of(o.body_));
        return *this;
    }
    DictStore& operator=(const Map& m) {
        replace(m.empty() ? nullptr : new Body{m, {}, {}, 0});
        return *this;
    }
    iterator begin() { return seen().begin(); }
    iterator end() { return seen().end(); }
    const_iterator begin() const { return seen().begin(); }
    const_iterator end() const { return seen().end(); }
    iterator find(const std::string& k) { return seen().find(k); }
    const_iterator find(const std::string& k) const { return seen().find(k); }
    size_t count(const std::string& k) const { return seen().count(k); }
    size_t size() const { return body_ ? body_->map.size() : 0; }
    bool empty() const { return size() == 0; }
    void*& operator[](const std::string& k) {
        Body& b = own();
        ++b.edits;
        return b.map[k];
    }
    template <typename K>
    auto emplace(K&& k, void* v) {
        Body& b = own();
        ++b.edits;
        return b.map.emplace(std::forward<K>(k), v);
    }
    void erase(iterator it) {
        void* const key = taken(body_->held, it->first);
        void* const walked = taken(body_->walked, it->first);
        ++body_->edits;
        body_->map.erase(it);
        if (walked) dict_key_release(walked);
        if (key) dict_key_release(key);  // last: its -dealloc may look at the dictionary
    }
    void clear() {
        if (!body_) return;
        Map held, walked;
        held.swap(body_->held);
        walked.swap(body_->walked);
        ++body_->edits;
        body_->map.clear();
        for (const auto& kv : walked) dict_key_release(kv.second);
        for (const auto& kv : held) dict_key_release(kv.second);
    }
    // The next keys of a for-in loop, at most `room`; `at` (three words, zero at first) is where the loop is.
    // `key_of` gives the object of a stored key, *made: a new one, +1. Such a one stays with its entry, so every loop gets
    // the same object, as in Foundation. Several threads may walk one dictionary at the same time.
    size_t walk(uint64_t* at, void** out, size_t room, void* (*key_of)(const DictStore&, const std::string&, bool* made)) const {
        if (!body_) return 0;
        static std::mutex* const s_mtx = new std::mutex;
        std::lock_guard<std::mutex> lock(*s_mtx);
        static_assert(sizeof(iterator) == sizeof(at[1]) && std::is_trivially_copyable_v<iterator>);
        Map& map = body_->map;
        iterator it = map.begin();
        if (at[0] != 0 && at[2] == body_->edits) std::memcpy(&it, &at[1], sizeof(it));
        else std::advance(it, static_cast<ptrdiff_t>(std::min<size_t>(at[0], map.size())));
        size_t n = 0;
        for (; n < room && it != map.end(); ++it) {
            const auto w = body_->walked.find(it->first);
            void* key = w != body_->walked.end() ? w->second : nullptr;
            if (!key) {
                bool made = false;
                key = key_of(*this, it->first, &made);
                if (made) body_->walked.emplace(it->first, key);
            }
            out[n++] = key;
        }
        at[0] += n;
        std::memcpy(&at[1], &it, sizeof(it));
        at[2] = body_->edits;
        return n;
    }
    // `key`, the object behind the stored key `k`, stays alive while `k` is in here. Nothing to do for strings, numbers
    // and data. The first one stays when a key is put again, as in Foundation.
    void hold_key(const std::string& k, void* key) {
        if (!key || !cf_key_needs_object(k)) return;
        Map& held = own().held;
        if (held.find(k) == held.end()) held.emplace(k, dict_key_hold(key, k));
    }
    void* held_key(const std::string& k) const {
        if (!body_ || body_->held.empty()) return nullptr;
        const auto it = body_->held.find(k);
        return it != body_->held.end() ? it->second : nullptr;
    }

private:
    struct Body {
        Map map;
        Map held;    // stored key -> its object, +1
        Map walked;  // stored key -> the object made for a for-in loop (walk), +1
        unsigned long edits = 0;  // counts the changes of `map`
    };
    static void* taken(Map& from, const std::string& k) {
        const auto it = from.find(k);
        if (it == from.end()) return nullptr;
        void* const key = it->second;
        from.erase(it);
        return key;
    }
    // Nothing is ever put into this one: what adds goes through own().
    static Map& none() {
        static Map* const m = new Map;
        return *m;
    }
    Map& seen() const { return body_ ? body_->map : none(); }
    Body& own() {
        if (!body_) body_ = new Body;
        return *body_;
    }
    static Body* copy_of(const Body* b) {
        if (!b || b->map.empty()) return nullptr;
        for (const auto& kv : b->held) dict_key_retain(kv.second);
        return new Body{b->map, b->held, {}, 0};
    }
    static void drop(Body* b) {
        if (!b) return;
        for (const auto& kv : b->walked) dict_key_release(kv.second);
        for (const auto& kv : b->held) dict_key_release(kv.second);
        delete b;
    }
    void replace(Body* made) {
        Body* const old = body_;
        body_ = made;
        drop(old);
    }
    Body* body_ = nullptr;
};
// The key object for the stored key `k` of `kv`; *made: a new one (+1), else the dictionary's own.
void* cf_key_object(const DictStore& kv, const std::string& k, bool* made);
// NSSet / NSMutableSet for the CFSet functions (toll-free bridged). cf_ns_set_member: nullptr when it is not in the set.
bool cf_is_ns_set(const void* obj);
std::vector<void*> cf_ns_set_objects(const void* set);
void* cf_ns_set_member(const void* set, const void* value);
enum class CfSetChange { kAdd, kRemove, kClear };
void cf_ns_set_change(void* set, void* value, CfSetChange what);
// A bundle's Info.plist, XML or binary, as the dictionary -infoDictionary answers: every value with its own type (+1,
// never nullptr). A file that is no property list as a whole gives the top-level strings found in it.
void* cf_info_dictionary(const std::string& bytes);
// A string of such a dictionary; "" when the key is not there or its value is of another type.
std::string cf_info_string(const void* info, const std::string& key);
// The same straight from the bytes of the file, without making any object: also before the runtime's classes are there.
std::string info_plist_string(const std::string& bytes, const std::string& key);
// Kind of a host Foundation / CF object (CFGetTypeID).
enum class CfKind { kNull, kString, kData, kArray, kDictionary, kNumber, kBoolean, kOther };
CfKind cf_kind_of(const void* obj);
// An array, a dictionary or data of a program's own class, which has nothing of the structures these files read (what
// Swift hands over; frameworks_foreign.inl): it is asked by messages, or its contents are copied into one of ours, +1.
bool cf_is_foreign_kind(const void* obj, CfKind kind);
void* cf_copy_of_foreign(const void* obj);
// Value of a number object: NSNumber, kCFBooleanTrue / False, the game's NSConstantIntegerNumber literals.
struct CfNumberValue {
    int64_t i = 0;
    double f = 0.0;
    bool is_float = false;
    bool is_unsigned = false;  // `i` holds a uint64_t
};
bool cf_number_value(const void* obj, CfNumberValue* out);  // false: not a number object
int64_t number_as_int(const void* number);     // 0 for anything that is not a number
double number_as_double(const void* number);
// For a method of ours that has read a dictionary or an array the game gave it and keeps nothing of it: gives back the
// extra reference of every literal in it (objc::drop_factory_ref), the container's own included.
void drop_literal_refs(void* container);
// "<what>: object %p of class X, called from game vm 0x..., thread ..." once per (what, class): for a CF / Foundation
// shim handed an object it does not handle. `what` must be a string literal (it is part of the key).
void cf_log_once_per_class(const char* what, const void* obj, const void* caller);

// The one object of an AppKit / Foundation string constant, by its name without the leading underscore
// ("NSWindowDidResizeNotification"): what the game's imported symbol holds, and the name of every notification the
// runtime posts under it. Games compare notification names with == against the constant (UE5
// FMacApplication::ProcessEvent, Palworld 0x103ee0308), so a new string with the same text is no notification to them.
void* framework_string_constant(const char* name);

// --- The main thread's run loop, for other shims (engine modules)---------------------------------------------------
// fn runs on the main thread at every turn of the main run loop (-[NSApplication run], nextEventMatchingMask:, ...),
// after the main dispatch queue: the CFRunLoop sources of the main thread are performed there.
void set_main_run_loop_extra_tick(void (*fn)());
// fn sees every NSLog line the game writes (the format string, arguments not expanded), on the calling thread.
void set_nslog_observer(void (*fn)(const std::string& text));
// Wakes the main run loop out of its wait (any thread).
void wake_main_run_loop_now();
// CFRunLoopRunInMode on the main thread: one turn of the main run loop (timers, dispatch queue, input, the extra
// tick), and a wait of up to wait_ms for a wake-up (or the next NSTimer).
void main_run_loop_tick();
void main_run_loop_wait(int64_t wait_ms);
// From here on a block for the main queue ends that wait.
void main_run_loop_wakes_for_blocks();

// Foundation / CoreFoundation beyond the core's own set (frameworks_core_extra.inl): NSString formatting, NSNumber,
// mutable arrays and dictionaries, NSFileManager, NSError, NSURL, NSLocale, NSUserDefaults, NSCondition, mutable
// CFDictionary, CFEqual ... Called by an engine module after register_framework_shims; it replaces the thin
// versions of the same classes' methods, so games that were tested without it are not given it.
void register_foundation_extras(loader::SymbolResolver& resolver);

// Registers CoreFoundation, Foundation, AppKit, CoreGraphics, IOKit,
// QuartzCore, GameController, CoreHaptics, Audio stubs/shims strictly
// covering symbols imported by Cyberpunk 2077.
void register_framework_shims(loader::SymbolResolver& resolver);

}  // namespace machlator::frameworks

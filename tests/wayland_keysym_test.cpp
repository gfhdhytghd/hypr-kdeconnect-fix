#include "wayland_test_harness.hpp"
#include "xdg-output-unstable-v1-server-protocol.h"

#include <cmath>

bool failKeymapWrite = false;
int keymapWriteAttempts = 0;
extern "C" int __real_ftruncate(int, off_t);
extern "C" int __wrap_ftruncate(int fd, off_t size) {
  ++keymapWriteAttempts;
  if (failKeymapWrite) {
    errno = ENOSPC;
    return -1;
  }
  return __real_ftruncate(fd, size);
}
namespace {
struct Output {
  int x, y, width, height, scale, transform;
  wl_global* global = nullptr;
};

void bindOutput(wl_client* client, void* data, uint32_t version, uint32_t id) {
  auto* output = static_cast<Output*>(data);
  auto* resource = wl_resource_create(client, &wl_output_interface, version, id);
  static const struct wl_output_interface impl = {destroy};
  wl_resource_set_implementation(resource, &impl, data, nullptr);
  wl_output_send_geometry(resource, output->x, output->y, 0, 0, 0,
                          "test", "output", output->transform);
  wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT, output->width, output->height, 60000);
  if (version >= 2) {
    wl_output_send_scale(resource, output->scale);
    wl_output_send_done(resource);
  }
}

void getLogicalOutput(wl_client* client, wl_resource*, uint32_t id, wl_resource* output) {
  auto* resource = wl_resource_create(client, &zxdg_output_v1_interface, 3, id);
  static const struct zxdg_output_v1_interface impl = {destroy};
  wl_resource_set_implementation(resource, &impl, nullptr, nullptr);
  const auto* geometry = static_cast<const Output*>(wl_resource_get_user_data(output));
  check(geometry->x == -1600, "logical output requested for the v4 output");
  zxdg_output_v1_send_logical_position(resource, -1600, -100);
  zxdg_output_v1_send_logical_size(resource, 1600, 900);
  wl_output_send_done(output);
}

void bindOutputManager(wl_client* client, void*, uint32_t version, uint32_t id) {
  auto* resource = wl_resource_create(client, &zxdg_output_manager_v1_interface, version, id);
  static const struct zxdg_output_manager_v1_interface impl = {destroy, getLogicalOutput};
  wl_resource_set_implementation(resource, &impl, nullptr, nullptr);
}

wl_client* rejectKeyboardFor = nullptr;

void createTestKeyboard(wl_client* client, wl_resource* manager, wl_resource* seat, uint32_t id) {
  if (client == rejectKeyboardFor)
    wl_resource_post_error(manager, 0, "test refused virtual keyboard");
  else
    newKeyboard(client, manager, seat, id);
}

void bindTestKeyboard(wl_client* client, void*, uint32_t version, uint32_t id) {
  auto* manager = wl_resource_create(client, &zwp_virtual_keyboard_manager_v1_interface, version, id);
  static const struct zwp_virtual_keyboard_manager_v1_interface impl = {createTestKeyboard};
  wl_resource_set_implementation(manager, &impl, nullptr, nullptr);
}

struct ServerControl {
  wl_display* display;
  wl_client* client;
  wl_global* left;
};

int controlServer(int fd, uint32_t, void* data) {
  auto& control = *static_cast<ServerControl*>(data);
  char action;
  if (read(fd, &action, 1) != 1)
    return 0;
  if (action == 'r')
    wl_global_destroy(control.left);
  if (action == 'd')
    wl_client_destroy(control.client);
  if (action == 'q')
    wl_display_terminate(control.display);
  return 0;
}
}

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  setenv("XKB_DEFAULT_LAYOUT", "pl", 1);
  setenv("XKB_DEFAULT_VARIANT", "", 1);
  setenv("XKB_DEFAULT_OPTIONS", "", 1);
  // Never fall back to the real session when WAYLAND_SOCKET is consumed.
  setenv("WAYLAND_DISPLAY", "/dev/null", 1);
  int sockets[2], firstAttempt[2], badSync[2], retry[2], control[2];
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0,
        "socketpair");
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, firstAttempt) == 0,
        "failed setup socketpair");
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, badSync) == 0,
        "failed sync socketpair");
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, retry) == 0,
        "reconnection socketpair");
  check(pipe(control) == 0, "control pipe");
  auto *server = wl_display_create();
  wl_global_create(server, &wl_seat_interface, 9, nullptr, bindSeat);
  wl_global_create(server, &zwp_virtual_keyboard_manager_v1_interface, 1,
                   nullptr, bindTestKeyboard);
  wl_global_create(server, &zwlr_virtual_pointer_manager_v1_interface, 2,
                   nullptr, bindPointer);
  Output left{-1600, 0, 2400, 1350, 2, WL_OUTPUT_TRANSFORM_NORMAL};
  Output right{0, 0, 900, 1200, 1, WL_OUTPUT_TRANSFORM_90};
  left.global = wl_global_create(server, &wl_output_interface, 4, &left, bindOutput);
  // A version-1 output exercises the core-protocol fallback.
  right.global = wl_global_create(server, &wl_output_interface, 1, &right, bindOutput);
  wl_global_create(server, &zxdg_output_manager_v1_interface, 3, nullptr, bindOutputManager);
  ServerControl serverControl{server, wl_client_create(server, sockets[0]), left.global};
  wl_client_create(server, firstAttempt[0]);
  rejectKeyboardFor = wl_client_create(server, badSync[0]);
  wl_client_create(server, retry[0]);
  auto *stopSource =
      wl_event_loop_add_fd(wl_display_get_event_loop(server), control[0],
                           WL_EVENT_READABLE, controlServer, &serverControl);
  setenv("WAYLAND_SOCKET", std::to_string(firstAttempt[1]).c_str(), 1);
  std::thread thread([&] { wl_display_run(server); });
  int result = 0;
  try {
    hkcf::WaylandInput input;
    failKeymapWrite = true;
    check(!input.ensureReady(), "first setup reports a keymap failure");
    check(!input.ensureReady(), "partial devices do not make a subsequent setup ready");
    failKeymapWrite = false;
    setenv("WAYLAND_SOCKET", std::to_string(badSync[1]).c_str(), 1);
    check(!input.ensureReady(), "first device roundtrip reports a protocol error");
    check(!input.ensureReady(), "failed roundtrip does not leave ready devices");
    setenv("WAYLAND_SOCKET", std::to_string(sockets[1]).c_str(), 1);
    check(input.ensureReady(), "isolated input ready after failed setup");
    check(input.logicalBounds() == QRect(-1600, -100, 2800, 1000), "logical multi-output bounds");
    const auto sync = [&] {
      const int before = capture.frames;
      check(input.pointerMotion(0, 0), "barrier motion");
      QElapsedTimer timer;
      timer.start();
      while (capture.frames == before && timer.elapsed() < 3000)
        QThread::msleep(1);
      check(capture.frames > before, "Wayland event barrier");
    };
    for (const auto& [x, expected] : {std::pair{-1200, 400u}, {-400, 1200u}, {600, 2200u}}) {
      for (bool useEisCoordinates : {false, true}) {
        const auto extent = useEisCoordinates ? std::optional{QSize(2800, 1000)} : std::nullopt;
        check(input.pointerMotionAbsolute(useEisCoordinates ? x + 1600 : x,
                                           useEisCoordinates ? 300 : 200, extent),
              "absolute layout coordinates");
        sync();
        std::lock_guard lock(capture.mutex);
        check(capture.x == expected && capture.y == 300 && capture.w == 2800 && capture.h == 1000,
              "absolute request uses both outputs and negative origin");
      }
    }
    check(input.pointerAxis(0.1, -0.2, true, true), "smooth scroll with finish");
    sync();
    {
      std::lock_guard lock(capture.mutex);
      const auto& axes = capture.axes;
      check(axes.size() == 4 && axes[0].axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL &&
            std::abs(axes[0].value - 0.1) < 0.002 && std::abs(axes[1].value + 0.2) < 0.002 &&
            !axes[0].stopped && !axes[1].stopped && axes[2].stopped && axes[3].stopped,
            "small continuous deltas survive before both stop requests");
    }
    const auto released = [&] {
      sync();
      std::lock_guard lock(capture.mutex);
      check(!capture.mods.empty() && capture.mods.back() == 0,
            "no synthesized Shift remains pressed");
    };
    for (int repeats : {1, 2, 5}) {
      for (int i = 0; i < repeats; ++i)
        check(input.keyboardKeysym('A', true), "uppercase press/repeat");
      check(input.keyboardKeysym('A', false), "uppercase release");
      released();
    }
    check(input.keyboardKeysym('A', true), "first shifted keysym");
    check(input.keyboardKeysym('B', true), "second shifted keysym");
    check(input.keyboardKeysym('A', true), "repeat first shifted keysym");
    check(input.keyboardKeysym('A', false), "release first shifted keysym");
    sync();
    {
      std::lock_guard lock(capture.mutex);
      check(capture.mods.back() != 0, "other shifted keysym retains Shift");
    }
    check(input.keyboardKeysym('B', false), "release final shifted keysym");
    released();
    for (int i = 0; i < 3; ++i) {
      check(input.keyboardKeysym('A', true), "balanced press");
      check(input.keyboardKeysym('A', false), "balanced release");
    }
    released();
    check(input.keyboardKeysym(XKB_KEY_aogonek, true), "AltGr press");
    check(input.keyboardKeysym(XKB_KEY_aogonek, true), "AltGr repeat");
    check(input.keyboardKeysym(XKB_KEY_eogonek, true), "overlapping AltGr press");
    check(input.keyboardKeysym(XKB_KEY_Aogonek, true), "Shift plus AltGr press");
    sync();
    {
      std::lock_guard lock(capture.mutex);
      check(capture.symbols.back() == XKB_KEY_Aogonek, "Shift plus AltGr selects Aogonek");
    }
    check(input.keyboardKeysym(XKB_KEY_Aogonek, false), "Shift plus AltGr release");
    check(input.keyboardKeysym(XKB_KEY_aogonek, false), "first AltGr release");
    sync();
    {
      std::lock_guard lock(capture.mutex);
      check(capture.mods.back() != 0, "remaining AltGr hold retains its modifier");
    }
    check(input.keyboardKeysym(XKB_KEY_eogonek, false), "last AltGr release");
    released();
    {
      hkcf::InputState state(input);
      int owner;
      check(state.keyboardKeycode(&owner, KEY_LEFTSHIFT, true), "Shift held before replacement");
      const auto attempts = keymapWriteAttempts;
      check(!state.keyboardKeysym(&owner, XKB_KEY_Greek_alpha, true), "held Shift refuses dynamic symbol");
      check(keymapWriteAttempts == attempts, "held Shift refusal does not attempt upload");
      state.releaseOwner(&owner);
      released();

      // A long session must not accumulate history that prevents replacement.
      for (int i = 0; i < 1000; ++i) {
        check(input.keyboardKeysym('a', true), "long session press");
        check(input.keyboardKeysym('a', false), "long session release");
        // Let the server drain the socket so flush never sees EAGAIN.
        if (i % 64 == 0)
          sync();
      }
      check(input.keyboardKeycode(KEY_CAPSLOCK, true), "lock Caps Lock press");
      check(input.keyboardKeycode(KEY_CAPSLOCK, false), "lock Caps Lock release");
      check(state.keyboardKeysym(&owner, XKB_KEY_Greek_alpha, true), "dynamic Unicode press with Caps Lock locked");
      sync();
      int maps;
      {
        std::lock_guard lock(capture.mutex);
        maps = capture.maps;
        check(!capture.mapError && maps == 2, "dynamic keymap compiles and uploads once");
        // Locked Caps Lock capitalizes the dynamic symbol, as on a real keyboard.
        check(capture.symbols.back() == XKB_KEY_Greek_ALPHA, "uploaded keymap maps Unicode");
        check(xkb_state_mod_name_is_active(capture.state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED),
              "replacement preserves locked Caps Lock");
      }
      check(state.keyboardKeysym(&owner, XKB_KEY_Greek_alpha, true), "dynamic Unicode repeat");
      check(state.keyboardKeysym(&owner, XKB_KEY_Greek_alpha, false), "dynamic Unicode release");
      state.releaseOwner(&owner);
      check(input.keyboardKeycode(KEY_CAPSLOCK, true), "unlock Caps Lock press");
      check(input.keyboardKeycode(KEY_CAPSLOCK, false), "unlock Caps Lock release");
      released();
      {
        std::lock_guard lock(capture.mutex);
        check(!xkb_state_mod_name_is_active(capture.state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED),
              "later Caps Lock press and release unlocks after replacement");
        check(capture.maps == maps, "mapped Unicode repeat and release do not upload");
      }
    }
    {
      hkcf::InputState state(input);
      int owner;
      int maps;
      std::size_t before;
      sync();
      {
        std::lock_guard lock(capture.mutex);
        maps = capture.maps;
        before = capture.keys.size();
      }
      const auto attempts = keymapWriteAttempts;
      failKeymapWrite = true;
      check(!state.keyboardKeysym(&owner, XKB_KEY_Cyrillic_ya, true), "failed upload rejects owned symbol press");
      check(state.keyboardKeysym(&owner, XKB_KEY_Cyrillic_ya, false), "failed press leaves no owned symbol to release");
      state.releaseOwner(&owner);
      released();
      for (std::uint32_t code = 1; code <= KEY_MAX; ++code)
        check(!input.isKeycodePressed(code), "failed upload leaves no key stuck");
      {
        std::lock_guard lock(capture.mutex);
        check(capture.maps == maps && capture.keys.size() == before, "failed upload sends neither map nor keys");
      }
      check(keymapWriteAttempts == attempts + 1, "failure attempts exactly one upload");
      // Presses and releases of mapped/raw keys never retry the failed map.
      check(input.keyboardKeysym('Z', true), "base symbol works while uploads fail");
      check(input.keyboardKeysym('Z', false), "base symbol releases while uploads fail");
      check(input.keyboardKeycode(KEY_B, true), "raw key works while uploads fail");
      check(input.keyboardKeycode(KEY_B, false), "raw key releases while uploads fail");
      check(keymapWriteAttempts == attempts + 1, "presses and releases do not retry uploads");
      failKeymapWrite = false;
      check(state.keyboardKeysym(&owner, XKB_KEY_Cyrillic_ya, true), "retry rolled back symbol");
      sync();
      {
        std::lock_guard lock(capture.mutex);
        check(capture.maps == maps + 1, "retry uploads the remapped symbol once");
        check(capture.symbols.back() == XKB_KEY_Cyrillic_ya, "retry maps the requested symbol");
      }
      check(state.keyboardKeysym(&owner, XKB_KEY_Cyrillic_ya, true), "retry symbol repeat");
      check(state.keyboardKeysym(&owner, XKB_KEY_Cyrillic_ya, false), "retry symbol release");
      state.releaseOwner(&owner);
      check(keymapWriteAttempts == attempts + 2, "retry maps once with no repeat/release upload");
      released();

      failKeymapWrite = true;
      check(!input.keyboardKeysym(XKB_KEY_Greek_beta, true), "failed upload rejects direct symbol press");
      check(input.keyboardKeysym(XKB_KEY_Greek_beta, false), "failed direct press leaves no hold");
      failKeymapWrite = false;
      check(input.keyboardKeysym(XKB_KEY_Greek_beta, true), "retry direct symbol after rollback");
      check(input.keyboardKeysym(XKB_KEY_Greek_beta, false), "release retried direct symbol");
      released();
      for (std::uint32_t code = 1; code <= KEY_MAX; ++code)
        check(!input.isKeycodePressed(code), "retry leaves no key stuck");
    }
    for (bool releaseRawFirst : {false, true}) {
      hkcf::InputState state(input);
      int rawOwner, symbolOwner;
      check(state.keyboardKeycode(&rawOwner, KEY_LEFTSHIFT, true),
            "raw owner Shift");
      check(state.keyboardKeycode(&rawOwner, KEY_A, true), "raw owner A");
      check(state.keyboardKeysym(&symbolOwner, 'A', true),
            "symbol owner uppercase A");
      check(state.keyboardKeysym(&symbolOwner, 'A', true),
            "symbol owner repeat");
      state.releaseOwner(releaseRawFirst ? &rawOwner : &symbolOwner);
      sync();
      {
        std::lock_guard lock(capture.mutex);
        check(capture.mods.back() != 0,
              "remaining owner keeps real XKB Shift depressed");
      }
      state.releaseOwner(releaseRawFirst ? &symbolOwner : &rawOwner);
      released();
    }
    {
      hkcf::InputState state(input);
      int owner;
      std::size_t before;
      {
        std::lock_guard lock(capture.mutex);
        before = capture.keys.size();
      }
      for (int i = 0; i < 3; ++i)
        check(state.keyboardKeysym(&owner, 'A', true),
              "owned uppercase repeat");
      check(state.keyboardKeysym(&owner, 'A', false),
            "owned uppercase release");
      released();
      {
        std::lock_guard lock(capture.mutex);
        const std::vector<Key> expected{{KEY_LEFTSHIFT, 1}, {KEY_A, 1},
                                        {KEY_A, 1},         {KEY_A, 1},
                                        {KEY_A, 0},         {KEY_LEFTSHIFT, 0}};
        check(capture.keys.size() == before + expected.size(),
              "owned keysym repeats reach Wayland");
        for (std::size_t i = 0; i < expected.size(); ++i)
          check(capture.keys[before + i].code == expected[i].code &&
                    capture.keys[before + i].state == expected[i].state,
                "owned keysym repeat event ordering");
      }
    }
    for (uint32_t modifier : {KEY_LEFTSHIFT, KEY_LEFTCTRL, KEY_LEFTALT}) {
      hkcf::InputState state(input);
      int owner;
      for (int i = 0; i < 3; ++i)
        check(state.keyboardKeycode(&owner, modifier, true),
              "owned modifier repeat");
      check(state.keyboardKeycode(&owner, modifier, false),
            "owned modifier release");
      released();
    }
    int owner, nextOwner;
    hkcf::InputState state(input);
    check(state.keyboardKeycode(&owner, KEY_LEFTCTRL, true), "hold Ctrl before disconnect");
    sync();
    check(write(control[1], "r", 1) == 1, "remove left output");
    const auto wait = [&](auto predicate) {
      QElapsedTimer timer;
      timer.start();
      while (!predicate() && timer.elapsed() < 3000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
      }
      return predicate();
    };
    check(wait([&] { return input.logicalBounds() == QRect(0, 0, 1200, 900); }),
          "idle Wayland notifier processes output removal");
    check(!input.pointerMotionAbsolute(0, 0, QSize(2800, 1000)),
          "pre-resize EIS coordinates cannot move the new layout");
    const auto generation = input.generation();
    check(write(control[1], "d", 1) == 1, "disconnect active client");
    check(wait([&] { return input.generation() != generation; }), "idle Wayland notifier detects disconnect");
    check(!input.ensureReady(), "disconnected input reports unavailable");
    setenv("WAYLAND_SOCKET", std::to_string(retry[1]).c_str(), 1);
    check(state.keyboardKeycode(&nextOwner, KEY_LEFTCTRL, true), "reconnect and press previously held Ctrl");
    sync();
    check(input.isKeycodePressed(KEY_LEFTCTRL), "old owner cannot suppress the press on the new keyboard");
    state.releaseOwner(&nextOwner);
    released();

    std::cout << "Shifted keysym repeat and release tests passed on isolated "
                 "Wayland server\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    result = 1;
  }
  check(write(control[1], "q", 1) == 1, "stop server");
  thread.join();
  wl_event_source_remove(stopSource);
  wl_display_destroy_clients(server);
  wl_display_destroy(server);
  if (capture.state) xkb_state_unref(capture.state);
  close(control[0]);
  close(control[1]);
  return result;
}

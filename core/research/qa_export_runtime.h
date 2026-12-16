#pragma once
struct PlainJoystickState;
namespace qa {
#if defined(_WIN32) && !defined(LIBRETRO) && !defined(TARGET_UWP) && !defined(FLYCAST_RESEARCH_STANDALONE_TESTS)
bool headless();
void requestExit();
void redirect(unsigned fad, unsigned char *sector);
void configure(int& argc, char **argv);
int run();
bool vblank();
bool getPad(unsigned player, PlainJoystickState& pad);
#else
inline void requestExit() {}
inline void redirect(unsigned, unsigned char *) {}
inline bool headless() { return false; }
inline void configure(int&, char **) {}
inline int run() { return 1; }
inline bool vblank() { return false; }
inline bool getPad(unsigned, PlainJoystickState&) { return false; }
#endif
}

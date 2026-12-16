#pragma once
#include <vector>
#include <string>
struct PlainJoystickState;
namespace qa {
#if defined(_WIN32) && !defined(LIBRETRO) && !defined(TARGET_UWP) && !defined(FLYCAST_RESEARCH_STANDALONE_TESTS)
bool headless();
bool dumpingPasses();
unsigned channelFrame(const char *list);
void channelImage(const char *list, const char *channel, unsigned w, unsigned h, const std::vector<unsigned char>& rgb);
void passImage(const char *list, unsigned pass, unsigned draws, unsigned addr, bool rtt,
		unsigned w, unsigned h, std::vector<unsigned char> rgb);
void stateFile(const std::string& path, bool save);
unsigned step(unsigned count, bool capture);
unsigned captureNow();
void setPad(unsigned player, unsigned buttons, int x, int y, unsigned lt, unsigned rt);
void requestExit();
void redirect(unsigned fad, unsigned char *sector);
void configure(int& argc, char **argv);
int run();
bool vblank();
bool getPad(unsigned player, PlainJoystickState& pad);
#else
inline bool dumpingPasses() { return false; }
inline unsigned channelFrame(const char *) { return 0; }
inline void channelImage(const char *, const char *, unsigned, unsigned, const std::vector<unsigned char>&) {}
inline void passImage(const char *, unsigned, unsigned, unsigned, bool, unsigned, unsigned, std::vector<unsigned char>) {}
inline void stateFile(const std::string&, bool) {}
inline unsigned step(unsigned, bool) { return 0; }
inline unsigned captureNow() { return 0; }
inline void setPad(unsigned, unsigned, int, int, unsigned, unsigned) {}
inline void requestExit() {}
inline void redirect(unsigned, unsigned char *) {}
inline bool headless() { return false; }
inline void configure(int&, char **) {}
inline int run() { return 1; }
inline bool vblank() { return false; }
inline bool getPad(unsigned, PlainJoystickState&) { return false; }
#endif
}

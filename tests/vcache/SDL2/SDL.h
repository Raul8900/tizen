/* Only the clock and forward declarations used by the native network unit. */
#ifndef VC_TEST_CLOCK_H
#define VC_TEST_CLOCK_H
#include <stdint.h>
#include <time.h>
typedef uint32_t Uint32;
typedef struct SDL_Window SDL_Window;
typedef union SDL_Event SDL_Event;
typedef struct SDL_KeyboardEvent SDL_KeyboardEvent;
static inline Uint32 SDL_GetTicks(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  return (Uint32)((uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}
#endif

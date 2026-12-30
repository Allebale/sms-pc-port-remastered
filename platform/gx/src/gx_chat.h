// Multiplayer's text and voice chat in the window (gx_chat.cpp).
#ifndef SMS_GX_CHAT_H
#define SMS_GX_CHAT_H

union SDL_Event;

namespace gx {

#ifdef SMS_GX_HAVE_SDL2
bool chatOpen();
// True when the event was the chat's and must not reach the game.
bool chatHandleEvent(const SDL_Event& ev);
void chatTick();      // once an event pump, on the game thread
void chatShutdown();  // the microphone closed
#else
inline bool chatOpen() { return false; }
inline bool chatHandleEvent(const SDL_Event&) { return false; }
inline void chatTick() {}
inline void chatShutdown() {}
#endif

}  // namespace gx

#endif

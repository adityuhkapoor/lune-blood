#ifndef LUNE_BLOOD_ROBLOX_TYPES_H
#define LUNE_BLOOD_ROBLOX_TYPES_H

struct lua_State;

// Push the @lune/roblox module table onto the Lua stack.
int lb_open_roblox(lua_State* L);

#endif // LUNE_BLOOD_ROBLOX_TYPES_H

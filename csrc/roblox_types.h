#ifndef LUNE_BLOOD_ROBLOX_TYPES_H
#define LUNE_BLOOD_ROBLOX_TYPES_H

struct lua_State;

// Push the @lune/roblox module table onto the Lua stack.
int lb_open_roblox(lua_State* L);

// C function invoked by @lune/roblox to decode binary .rbxl/.rbxm via Blood host op 120.
int lb_rbxl_deserialize_lua(lua_State* L);

// C function invoked by @lune/roblox to decode XML .rbxlx/.rbxmx.
int lb_rbxlx_deserialize_lua(lua_State* L);

// C function invoked by @lune/roblox to encode binary .rbxl/.rbxm via Blood host op 121.
int lb_rbxl_serialize_lua(lua_State* L);

// C function returning the underlying Luau primitive type (bypassing Roblox userdata override).
int lb_rawtype_lua(lua_State* L);

// C function registering a @lune/roblox metatable so global type(v) returns "userdata"
// only for real @lune/roblox objects and never for user/mock tables with __type.
int lb_register_roblox_mt_lua(lua_State* L);

#endif // LUNE_BLOOD_ROBLOX_TYPES_H

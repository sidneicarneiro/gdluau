#include <utils.h>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <classes/luau_vm.h>
#include <classes/luau_function.h>

#include <cmath>
#include <vector>



// ColonyLUA: conversoes Godot <-> Lua seguras para qualquer valor.
// - Profundidade limitada e ciclos cortados (viram nil): nada recursa sem fim.
// - lua_checkstack antes de cada nivel: sem escrever alem da pilha Lua.
// - Nenhuma chamada que possa levantar erro Lua fora de um pcall (luaL_isarray
//   so usa lua_next a partir de nil ou de chaves que o proprio lua_next deu).
// - Strings Lua -> Godot sao decodificadas como UTF-8 com o tamanho explicito.
// - int64 vira numero Lua (double), sem truncar para 32 bits.
static const size_t GDLUAU_MAX_CONVERSION_DEPTH = 64;

static void pushvariant_at(lua_State *L, const godot::Variant &var, std::vector<godot::Variant> &path);

static bool on_path(const std::vector<godot::Variant> &path, const godot::Variant &container) {
    for (const godot::Variant &seen : path) {
        if (godot::UtilityFunctions::is_same(seen, container))
            return true;
    }
    return false;
}

static void pusharray_at(lua_State *L, const godot::Array &array, std::vector<godot::Variant> &path) {
    if (path.size() >= GDLUAU_MAX_CONVERSION_DEPTH || on_path(path, array) || !lua_checkstack(L, 3)) {
        lua_pushnil(L);
        return;
    }
    path.push_back(array);
    lua_createtable(L, (int)array.size(), 0);
    for (int64_t i = 0; i < array.size(); i++) {
        pushvariant_at(L, array[i], path);
        lua_rawseti(L, -2, (int)(i + 1));
    }
    path.pop_back();
}

static void pushdictionary_at(lua_State *L, const godot::Dictionary &dict, std::vector<godot::Variant> &path) {
    if (path.size() >= GDLUAU_MAX_CONVERSION_DEPTH || on_path(path, dict) || !lua_checkstack(L, 3)) {
        lua_pushnil(L);
        return;
    }
    path.push_back(dict);
    lua_createtable(L, 0, (int)dict.size());
    godot::Array keys = dict.keys();
    for (int64_t i = 0; i < keys.size(); i++) {
        godot::Variant key = keys[i];
        godot::Variant value = dict[key];
        pushvariant_at(L, key, path);
        if (lua_isnil(L, -1)) {
            lua_pop(L, 1); // chave sem representacao em Lua: entrada omitida
            continue;
        }
        if ((key.get_type() == godot::Variant::STRING || key.get_type() == godot::Variant::STRING_NAME) && value.get_type() == godot::Variant::CALLABLE) {
            lua_pushcallable(L, value.operator godot::Callable(), key.operator godot::String());
        } else {
            pushvariant_at(L, value, path);
        }
        lua_rawset(L, -3);
    }
    path.pop_back();
}

static void pushvariant_at(lua_State *L, const godot::Variant &var, std::vector<godot::Variant> &path) {
    switch (var.get_type())
    {
        case godot::Variant::Type::NIL:
            lua_pushnil(L);
            break;
        case godot::Variant::Type::STRING:
        case godot::Variant::Type::STRING_NAME: {
            godot::CharString utf8 = var.operator godot::String().utf8();
            lua_pushlstring(L, utf8.get_data(), (size_t)utf8.length());
            break;
        }
        case godot::Variant::Type::INT:
            // Luau numbers are doubles: lua_pushinteger would cut to 32 bits.
            lua_pushnumber(L, (double)var.operator int64_t());
            break;
        case godot::Variant::Type::FLOAT:
            lua_pushnumber(L, var.operator double());
            break;
        case godot::Variant::Type::BOOL:
            lua_pushboolean(L, var.operator bool());
            break;
        case godot::Variant::Type::ARRAY:
            pusharray_at(L, var.operator godot::Array(), path);
            break;
        case godot::Variant::Type::DICTIONARY:
            pushdictionary_at(L, var.operator godot::Dictionary(), path);
            break;

        case godot::Variant::Type::VECTOR2: {
            godot::Vector2 v = var.operator godot::Vector2();
            lua_pushvector(L, v.x, v.y, 0.0f);
            break;
        }

        case godot::Variant::Type::VECTOR2I: {
            godot::Vector2i v = var.operator godot::Vector2i();
            lua_pushvector(L, (float)v.x, (float)v.y, 0.0f);
            break;
        }

        case godot::Variant::Type::VECTOR3: {
            godot::Vector3 v = var.operator godot::Vector3();
            lua_pushvector(L, v.x, v.y, v.z);
            break;
        }

        case godot::Variant::Type::VECTOR3I: {
            godot::Vector3i v = var.operator godot::Vector3i();
            lua_pushvector(L, v.x, v.y, v.z);
            break;
        }

        case godot::Variant::Type::CALLABLE: {
            godot::Callable c = var.operator godot::Callable();
            lua_pushcallable(L, c, godot::String());
            break;
        }

        case godot::Variant::Type::OBJECT: {
            godot::Object *o = var.operator godot::Object *();
            if (o == nullptr)
                lua_pushnil(L);
            else
                lua_pushgdobject(L, o);
            break;
        }

        default: {
            lua_pushnil(L);
            break;
        }
    }
}

void lua_pushvariant(lua_State *L, const godot::Variant &var) {
    std::vector<godot::Variant> path;
    pushvariant_at(L, var, path);
}

void lua_pusharray(lua_State *L, const godot::Array &array) {
    std::vector<godot::Variant> path;
    pusharray_at(L, array, path);
}

void lua_pushdictionary(lua_State *L, const godot::Dictionary &dict) {
    std::vector<godot::Variant> path;
    pushdictionary_at(L, dict, path);
}


static godot::Variant tovariant_at(lua_State *L, int idx, std::vector<const void *> &path);

// Opens a table level: false (convert to nil) when too deep, cyclic, or out of
// Lua stack space.
static bool enter_table(lua_State *L, int idx, std::vector<const void *> &path) {
    const void *p = lua_topointer(L, idx);
    if (path.size() >= GDLUAU_MAX_CONVERSION_DEPTH || !lua_checkstack(L, 3))
        return false;
    for (const void *seen : path) {
        if (seen == p)
            return false;
    }
    path.push_back(p);
    return true;
}

static godot::Array toarray_at(lua_State *L, int idx, std::vector<const void *> &path) {
    godot::Array array;
    size_t length = lua_objlen(L, idx);
    for (size_t i = 1; i <= length; i++) {
        lua_rawgeti(L, idx, (int)i);
        array.push_back(tovariant_at(L, -1, path));
        lua_pop(L, 1);
    }
    return array;
}

static godot::Dictionary todictionary_at(lua_State *L, int idx, std::vector<const void *> &path) {
    godot::Dictionary dict;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        godot::Variant key = tovariant_at(L, -2, path);
        godot::Variant value = tovariant_at(L, -1, path);
        if (key.get_type() != godot::Variant::NIL)
            dict[key] = value;
        lua_pop(L, 1);
    }
    return dict;
}

static godot::Variant tovariant_at(lua_State *L, int idx, std::vector<const void *> &path) {
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
        case LUA_TNIL:
            return godot::Variant();

        case LUA_TBOOLEAN:
            return (bool)lua_toboolean(L, idx);

        case LUA_TNUMBER:
            return lua_tonumber(L, idx);

        case LUA_TVECTOR: {
            const float* vec = lua_tovector(L, idx);
            return godot::Vector3(vec[0], vec[1], vec[2]);
        }

        case LUA_TSTRING: {
            size_t len = 0;
            const char *s = lua_tolstring(L, idx, &len);
            return godot::String::utf8(s, (int64_t)len);
        }

        case LUA_TTABLE: {
            if (!enter_table(L, idx, path))
                return godot::Variant();
            godot::Variant out;
            if (luaL_isarray(L, idx))
                out = toarray_at(L, idx, path);
            else
                out = todictionary_at(L, idx, path);
            path.pop_back();
            return out;
        }

        case LUA_TFUNCTION:
            return lua_tofunction(L, idx);

        case LUA_TUSERDATA: {
            if (lua_isgdobject(L, idx))
                return lua_togdobject(L, idx);
            return godot::Variant();
        }

        default:
            return godot::Variant();
    }
}

godot::Variant lua_tovariant(lua_State *L, int idx) {
    std::vector<const void *> path;
    return tovariant_at(L, idx, path);
}

godot::Variant lua_toarray(lua_State *L, int idx) {
    if (!lua_istable(L, idx)) return godot::Variant();
    idx = lua_absindex(L, idx);
    std::vector<const void *> path;
    if (!enter_table(L, idx, path)) return godot::Array();
    return toarray_at(L, idx, path);
}

godot::Variant lua_todictionary(lua_State *L, int idx) {
    if (!lua_istable(L, idx)) return godot::Variant();
    idx = lua_absindex(L, idx);
    std::vector<const void *> path;
    if (!enter_table(L, idx, path)) return godot::Dictionary();
    return todictionary_at(L, idx, path);
}


// True when the table at `idx` holds exactly the keys 1..n (n = #t > 0).
// Only ever calls lua_next from nil or from a key lua_next returned, so it
// never raises "invalid key to 'next'".
bool luaL_isarray(lua_State *L, int idx) {
    if (!lua_istable(L, idx)) return false;
    idx = lua_absindex(L, idx);
    size_t size = lua_objlen(L, idx);
    if (size == 0 || !lua_checkstack(L, 2))
        return false;
    size_t count = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        bool in_range = false;
        if (lua_type(L, -2) == LUA_TNUMBER) {
            double k = lua_tonumber(L, -2);
            in_range = k >= 1.0 && k <= (double)size && k == std::floor(k);
        }
        lua_pop(L, 1); // value
        count++;
        if (!in_range || count > size) {
            lua_pop(L, 1); // key
            return false;
        }
    }
    return count == size;
}


int lua_pushcallable_method(lua_State *L) {
    godot::Callable *p_callable = (godot::Callable *)lua_touserdata(L, lua_upvalueindex(1));
    
    if (!p_callable->is_valid()) {
        godot::UtilityFunctions::push_error("[GDLUAU] Invalid callable called");
        luaL_error(L, "invalid callable called");
        return 0;
    }

    godot::Array args;
    godot::LuauVM *node = lua_getnode(L);
    // get_argument_count() de um Callable com bind() ja desconta os argumentos
    // fixados: subtrair get_bound_arguments_count() de novo escondia o node de
    // callables com dois ou mais binds.
    if (p_callable->get_argument_count() > 0) {
        args.push_back(node);
    }

    // ColonyLUA: repassa os argumentos da chamada Lua ao callable GDScript
    // (no trampolim original eles eram descartados — só o node chegava).
    int nargs_lua = lua_gettop(L);
    for (int i = 1; i <= nargs_lua; i++) {
        args.push_back(lua_tovariant(L, i));
    }

    // ColonyLUA: chamadas vindas de corrotinas chegam com o estado DELAS;
    // os métodos do LuauVM passam a operar nesse estado ativo até o fim.
    node->definir_estado_ativa(L);
    // ColonyLUA: o teto de heap fica suspenso enquanto o GDScript roda. Um erro
    // de memoria levantado por um push feito no callback atravessaria frames do
    // GDScript (C++ sem excecoes) e derrubaria o processo.
    node->suspend_memory_limit();
    auto nresults = p_callable->callv(args);
    node->resume_memory_limit();
    node->limpar_estado_ativa();
    if (nresults.get_type() != godot::Variant::Type::INT) {
        godot::UtilityFunctions::push_error("[GDLUAU] Invalid callable ", p_callable->get_method(), " return type (should be int, got ", godot::Variant::get_type_name(nresults.get_type()), ")");
        luaL_error(L, "invalid callable called");
        return 0;
    }
    return int(nresults);
}

void callable_dtor(void *ud) {
    godot::Callable *callable = static_cast<godot::Callable *>(ud);
    callable->~Callable();
}

void lua_pushcallable(lua_State *L, const godot::Callable &callable, const godot::String &debugname) {
    if (!callable.is_valid()) {
        godot::UtilityFunctions::push_error("[GDLUAU] Trying push invalid Callable");
        lua_pushnil(L); // keeps the stack size consistent..?
        return;
    }

    godot::Callable *p_callable = (godot::Callable *)lua_newuserdatadtor(L, sizeof(godot::Callable), callable_dtor);
    memnew_placement(p_callable, godot::Callable(callable));
    
    auto debugname_s = debugname.utf8();
    lua_pushcclosure(L, lua_pushcallable_method, debugname_s.get_data(), 1);
}


bool luaL_hasmetatable(lua_State* L, int idx, const char* tname) {
    if (!lua_getmetatable(L, idx))
        return false;
    luaL_getmetatable(L, tname);
    bool result = lua_rawequal(L, -2, -1);
    lua_pop(L, 2);
    return result;
}


enum ObjectTag : int {
    Object,
    RefCounted,
};

typedef struct ObjectWrapped {
    int64_t object_id;
} ObjectWrapped;

void lua_pushgdobject(lua_State *L, godot::Object *object) {
    if (object == NULL) {
        godot::print_error("trying to push `null` via lua_pushgdobject");
        return;
    }

    int tag = ObjectTag::Object;
    if (object->is_class("RefCounted")) {
        godot::RefCounted *refcounted = reinterpret_cast<godot::RefCounted *>(object);
        refcounted->reference();
        tag = ObjectTag::RefCounted;
    }
    ObjectWrapped *p_nodewrapped = (ObjectWrapped *)lua_newuserdatatagged(L, sizeof(ObjectWrapped), tag);
    p_nodewrapped->object_id = object->get_instance_id();
    luaL_getmetatable(L, "object");
    lua_setmetatable(L, -2);
}

void object_userdata_dtor(lua_State *L, void *data) {
    ObjectWrapped *p_nodewrapped = reinterpret_cast<ObjectWrapped *>(data);
    godot::Object *object = godot::ObjectDB::get_instance(p_nodewrapped->object_id);
    if (object == NULL) return;
    godot::RefCounted *refcounted = godot::Object::cast_to<godot::RefCounted>(object);
    if (refcounted == NULL) return;
    refcounted->unreference();
}

int lua_isgdobject(lua_State *L, int idx) {
    if (!lua_isuserdata(L, idx)) return 0; // Not userdata
    auto tag = lua_userdatatag(L, idx);
    if (!(tag == ObjectTag::Object || tag == ObjectTag::RefCounted)) {
        return 0;
    }
    
    return 1;
}

godot::Object *lua_togdobject(lua_State *L, int idx) {
    if (!lua_isgdobject(L, idx)) {
        return NULL;
    }

    ObjectWrapped *p_nodewrapped = (ObjectWrapped *)lua_touserdata(L, idx);
    return godot::ObjectDB::get_instance(p_nodewrapped->object_id);
}

godot::Object *luaL_checkgdobject(lua_State *L, int idx, const char *type, bool valid) {
    ObjectWrapped *p_nodewrapped = (ObjectWrapped *)luaL_checkudata(L, idx, type);
    godot::Object *object = godot::ObjectDB::get_instance(p_nodewrapped->object_id);
    if (valid && object == NULL) {
        luaL_argerrorL(L, idx, "is invalid");
        return NULL;
    }

    return object;
}



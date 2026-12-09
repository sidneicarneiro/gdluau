#pragma once

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <lua.h>
#include <lualib.h>
#include <luacode.h>

#include <string>
#include <utility>
#include <vector>

#include <classes/luau_function.h>
#include <classes/luau_metering.h>
#include <utils.h>


#define GDLUAU_REGISTRY_NODE_KEY "gdluau_node"


namespace godot {

class LuauVM : public Node {
    GDCLASS(LuauVM, Node)

private:
    lua_State* L_principal;            // estado principal da VM
    lua_State* estado_ativa = nullptr; // corrotina em execução durante callbacks
    void create_metatables();

    int64_t instruction_budget = 0;
    int64_t instructions_left = 0;
    void install_watchdog();
    // Pilha (chunk, linha) gravada no primeiro estouro do orçamento.
    static const int OVERFLOW_TRACE_DEPTH = 64;
    std::vector<std::pair<std::string, int64_t>> overflow_trace;
    void record_overflow_trace(lua_State *LL);
    bool overflow_recorded = false;

    // Teto de heap e custo de alocacao (ColonyLUA). Contabilizados no alocador.
    size_t memory_used = 0;          // bytes alocados agora por esta VM
    size_t memory_limit = 0;         // 0 = sem teto
    int memory_limit_suspended = 0;  // > 0: teto suspenso (callbacks GDScript)
    int64_t allocation_cost = 0;     // bytes por unidade do orcamento; 0 = gratis
    int64_t allocation_debt = 0;     // bytes alocados ainda nao cobrados
    // Growth allowed after the budget ran out, while the heap cap is on: the
    // native call running at that moment cannot be stopped before it returns
    // and would otherwise go on allocating up to the heap cap (one table.concat
    // built 60 MB). Past this, allocations fail ("not enough memory"), which
    // ends the call; the budget error is still the one reported.
    static const size_t OVERFLOW_ALLOCATION_SLACK = 1u << 20;
    size_t overflow_allocated = 0;   // growth since the budget ran out

    // Metering (ColonyLUA): straight-line runs and string work (see
    // luau_metering.h and luau_patch/gdluau_hooks.h).
    int64_t instruction_cost = 0;    // instructions per unit between safepoints; 0 = 1 unit each
    int64_t scan_cost = 0;           // bytes of string work per unit; 0 = free
    int64_t scan_debt = 0;           // bytes of string work not charged yet
    gdluau::RunCursor run_cursor;
    gdluau::PositionRing positions;
    // positions.count when the budget was first spent by work charged after the
    // fact at a safepoint (string work drained there), -1 otherwise.
    int64_t deferred_mark = -1;
    // Charges `units` the script already spent (allocations, string work).
    // `at` is the thread doing that work right now, when known: the lines it
    // is running are recorded when this charge spends the budget. Without it
    // the position ring says where the work was (deferred_mark).
    void charge_deferred(int64_t units, lua_State *at);
    // Moves the pending string work into the budget; true if the budget is
    // spent. `at` as in charge_deferred.
    bool drain_scan(lua_State *at);
    void refresh_scan_allowance();
    void raise_overflow(lua_State *LL);

    // Durante callbacks vindos de corrotinas, os métodos operam na pilha
    // da corrotina (o trampolim em utils.cpp registra o estado ativo).
    inline lua_State *get_L() { return estado_ativa != nullptr ? estado_ativa : L_principal; }

protected:
    static void _bind_methods();
    static void _bind_passthrough_methods();

public:
    LuauVM();
    ~LuauVM();

    void register_print();

    int load_string(const String &code, const String &chunkname);
    int do_string(const String &code, const String &chunkname);

    void open_libraries(const Array &libraries);
    void open_all_libraries();

    int64_t get_memory_usage_bytes();

    // Watchdog ColonyLUA: orçamento de instruções por execução (safepoints).
    void set_instruction_budget(int64_t budget);
    void reset_instruction_budget();
    int64_t get_instructions_left();
    // Estado ativo (corrotina) durante callbacks do trampolim.
    void definir_estado_ativa(lua_State *s);
    void limpar_estado_ativa();
    // Linha em execução no chunk do jogador (para realce na UI).
    int64_t current_call_line(const String &chunkname);
    // Linha do chunk em execução no último estouro do orçamento (-1 se nenhum).
    // When the budget was spent by an allocation or string work (charged after
    // the fact), the line of the code that did it.
    int64_t get_overflow_line(const String &chunkname);
    // Line of chunk `chunkname` where the last run was when it stopped (the last
    // safepoint position in that chunk), or -1. For errors raised without a
    // message handler, such as "not enough memory".
    int64_t get_fault_line(const String &chunkname);

    static void watchdog_interrupt(lua_State *LL, int gc);
    static void on_allocate(lua_State *LL, size_t osize, size_t nsize);
    static void scan_hook(lua_State *LL);
    static void scan_note(lua_State *LL);

    // A safepoint closing a straight-line run of n instructions costs
    // ceil(n / instructions_per_unit) units instead of 1, so code with no loop
    // or call cannot do unbounded work per unit. 0 = every safepoint costs 1.
    void set_instruction_cost(int64_t instructions_per_unit);
    int64_t get_instruction_cost();
    // Each `bytes_per_unit` bytes of string work (ordering strings, parsing a
    // string as a number, pattern matching) or table slots walked (next,
    // iteration, table.clear, table.maxn) cost 1 unit; once the budget is spent
    // the work is skipped or stopped and the script stops at its next safepoint
    // at the latest. 0 = free.
    void set_scan_cost(int64_t bytes_per_unit);
    int64_t get_scan_cost();

    // Teto de heap: uma alocacao que passaria de `bytes` falha e vira o erro
    // Lua "not enough memory" (nunca um abort). 0 = sem teto.
    void set_memory_limit(int64_t bytes);
    int64_t get_memory_limit();
    // Bytes alocados agora por esta VM.
    int64_t get_memory_used();
    // Cada `bytes_per_unit` bytes alocados gastam 1 unidade do orcamento de
    // instrucoes (o erro de estouro sai no proximo safepoint). 0 = gratis.
    // Every allocation counts, at the size Luau asked for (small objects too),
    // so the charge does not depend on the allocator's pages or the GC.
    void set_allocation_cost(int64_t bytes_per_unit);
    int64_t get_allocation_cost();
    // Suspende/retoma o teto (aninhavel); usado enquanto o GDScript roda.
    void suspend_memory_limit();
    void resume_memory_limit();
    // Chamados pelo alocador da VM.
    bool may_grow(size_t osize, size_t nsize);
    void account_resize(size_t osize, size_t nsize);


    // Bindings

    #pragma region GDLuau

    void lua_pushvariant(const Variant &var);
    void lua_pusharray(const Array &array);
    void lua_pushdictionary(const Dictionary &dictionary);

    Variant lua_tovariant(int index);
    Array lua_toarray(int index);
    Dictionary lua_todictionary(int index);
    
    Ref<LuauFunction> lua_tofunction(int index);
    Error lua_pushcallable(const Callable &callable, const String &debugname);

    void lua_pushobject(Object *node);
    Object *lua_toobject(int idx);
    bool (lua_isobject)(int idx);

    #pragma endregion

    #pragma region Default
    void lua_setreadonly(int index, bool enabled);

    void lua_call(int nargs, int nresults);
    void lua_concat(int n);
    void lua_createtable(int narr, int nrec);
    void lua_equal(int index1, int index2);
    void lua_error();
    void lua_getfenv(int index);
    int lua_getfield(int index, const String &key);
    void (lua_getglobal)(const String &key);
    bool lua_getmetatable(int index);
    int lua_gettable(int index);
    int lua_gettop();
    void lua_insert(int index);
    bool (lua_isboolean)(int index);
    bool (lua_isfunction)(int index);
    bool (lua_isnil)(int index);
    bool (lua_isnone)(int index);
    bool (lua_isnoneornil)(int index);
    bool lua_isnumber(int index);
    bool lua_isinteger(int index);
    bool(lua_isnumberx)(int index);
    bool lua_isstring(int index);
    bool (lua_istable)(int index);
    bool (lua_isthread)(int index);
    bool lua_isuserdata(int index);
    bool lua_lessthan(int index1, int index2);
    void (lua_newtable)();
    void (lua_newuserdata)(int size);
    bool lua_next(int index);
    int64_t lua_objlen(int index);
    int lua_pcall(int nargs, int nresults, int errfunc);
    void (lua_pop)(int n);
    void lua_pushnil();
    void lua_pushboolean(bool b);
    void lua_pushinteger(int x);
    void lua_pushnumber(float x);
    void lua_pushstring(const String &s);
    #if LUA_VECTOR_SIZE == 4
        void lua_pushvector(Vector4 v);
    #else
        void lua_pushvector(Vector3 v);
    #endif
    void lua_pushvalue(int index);
    bool lua_rawequal(int index1, int index2);
    void lua_rawget(int index);
    void lua_rawgeti(int index, int n);
    void lua_rawgetfield(int index, const String &key);
    void lua_rawset(int index);
    void lua_rawseti(int index, int n);
    void lua_rawsetfield(int index, const String &key);
    void lua_remove(int index);
    void lua_replace(int index);
    bool lua_setfenv(int index);
    void lua_setfield(int index, const String &key);
    void (lua_setglobal)(const String &key);
    bool lua_setmetatable(int index);
    void lua_settable(int index);
    void lua_settop(int index);

    int lua_status();
    bool lua_toboolean(int index);
    int64_t (lua_tointeger)(int index);
    double (lua_tonumber)(int index);
    String (lua_tostring)(int index);
    #if LUA_VECTOR_SIZE == 4
        Vector4 lua_tovector(int index);
    #else
        Vector3 lua_tovector(int index);
    #endif
    int lua_type(int index);
    String lua_typename(int type);
    String lua_getupvalue(int index, int n);
    String lua_setupvalue(int index, int n);
    int lua_gc(int what, int data);

    int lua_ref(int t);
    void lua_unref(int ref);
    int (lua_getref)(int ref);

    void lua_setsafeenv(int index, bool enabled);

    #pragma endregion

    #pragma region Auxiliary

    bool luaL_hasmetatable(int index, const String &tname);

    void(luaL_error)(const String &err);
    bool luaL_callmeta(int obj, const String &field);
    bool luaL_getmetafield(int obj, const String &field);
    bool luaL_newmetatable(const String &tname);
    bool (luaL_getmetatable)(const String &tname);
    void luaL_where(int lvl);
    void luaL_typerror(int nargs, const String &tname);
    void (luaL_argcheck)(bool cond, int narg, const String &msg);

    void luaL_checkany(int narg);
    int luaL_checkint(int narg);
    double luaL_checknumber(int narg);
    String(luaL_checkstring)(int narg);
    #if LUA_VECTOR_SIZE == 4
        Vector4 luaL_checkvector(int narg);
    #else
        Vector3 luaL_checkvector(int narg);
    #endif
    Object *luaL_checkobject(int narg, const godot::String &type, bool check_valid);
    void luaL_checktype(int narg, int type);
    void luaL_checkstack(int sz, const String &messsage);
    int luaL_checkoption(int narg, const Array &array, const String &def);

    void luaL_sandbox();

    #pragma endregion
};
}

void lua_setnode(lua_State* L, godot::LuauVM* node);
godot::LuauVM* lua_getnode(lua_State* L);

VARIANT_ENUM_CAST(lua_Status);
VARIANT_ENUM_CAST(lua_Type);
VARIANT_ENUM_CAST(lua_GCOp);

int luaopen_vector(lua_State *L);


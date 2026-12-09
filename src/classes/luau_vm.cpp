#include <classes/luau_vm.h>

#include <cstdlib>
#include <cstring>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/variant.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/classes/node.hpp>
#include <utils.h>
#include <gdluau_hooks.h>

// ColonyLUA: dentro dos métodos da classe, o estado usado é o ATIVO
// (corrotina em execução) — ver trampoline em utils.cpp.
#define L get_L()

void lua_setnode(lua_State* estado, godot::LuauVM* node) {
    lua_pushstring(estado, GDLUAU_REGISTRY_NODE_KEY);
    lua_pushlightuserdata(estado, node);
    lua_settable(estado, LUA_REGISTRYINDEX);
}

godot::LuauVM* lua_getnode(lua_State* estado) {
    lua_pushstring(estado, GDLUAU_REGISTRY_NODE_KEY);
    lua_gettable(estado, LUA_REGISTRYINDEX);
    if (!lua_islightuserdata(estado, -1)) {
        lua_pop(estado, 1);
        return nullptr;
    }
    void *userdata = lua_tolightuserdata(estado, -1);
    lua_pop(estado, 1);
    return reinterpret_cast<godot::LuauVM*>(userdata);
}

using namespace godot;


// Source: https://github.com/Fumohouse/godot-luau-script
// Based on the default implementation seen in the Lua 5.1 reference.
// ColonyLUA: `ud` is the LuauVM, which counts the bytes, enforces the heap cap
// (returning nullptr makes Luau raise "not enough memory") and charges the
// allocation cost against the instruction budget.
static void *lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    LuauVM *vm = static_cast<LuauVM *>(ud);
    if (nsize == 0) {
        // Lua assumes free(NULL) is ok. For Godot it is not.
        if (ptr) {
            memfree(ptr);
            vm->account_resize(osize, 0);
        }
        return nullptr;
    }

    if (!vm->may_grow(ptr ? osize : 0, nsize))
        return nullptr;
    void *block = memrealloc(ptr, nsize);
    if (block != nullptr)
        vm->account_resize(ptr ? osize : 0, nsize);
    return block;
}

static lua_CompileOptions luau_vm_compile_options = {
    // int optimizationLevel;
    1,

    // int debugLevel;
    1,
    
    // int typeInfoLevel;
    0,

    // int coverageLevel;
    0,

    // const char* vectorLib;
    nullptr,

    // const char* vectorCtor;
    "vector",

    // const char** mutableGlobals;
};

LuauVM::LuauVM() {
    L_principal = lua_newstate(lua_alloc, this);
    lua_setnode(L_principal, this);
    // ColonyLUA: the callbacks reach the VM through cb.userdata (no stack use,
    // so it is safe inside an allocation); every allocation is charged.
    lua_Callbacks *cb = lua_callbacks(L_principal);
    cb->userdata = this;
    cb->onallocate = &LuauVM::on_allocate;
    gdluau_scan_hook = &LuauVM::scan_hook;
    gdluau_scan_note = &LuauVM::scan_note;
    create_metatables();
}

LuauVM::~LuauVM() {
    lua_close(L_principal);
}

void LuauVM::_bind_methods() {
    ClassDB::bind_method(D_METHOD("load_string", "code", "chunkname"), &LuauVM::load_string, DEFVAL("loadstring"));
    ClassDB::bind_method(D_METHOD("do_string", "code", "chunkname"), &LuauVM::do_string, DEFVAL("dostring"));

    ClassDB::bind_method(D_METHOD("open_libraries", "libraries"), &LuauVM::open_libraries);
    ClassDB::bind_method(D_METHOD("open_all_libraries"), &LuauVM::open_all_libraries);

    ClassDB::bind_method(D_METHOD("set_instruction_budget", "budget"), &LuauVM::set_instruction_budget);
    ClassDB::bind_method(D_METHOD("reset_instruction_budget"), &LuauVM::reset_instruction_budget);
    ClassDB::bind_method(D_METHOD("get_instructions_left"), &LuauVM::get_instructions_left);
    ClassDB::bind_method(D_METHOD("current_call_line", "chunkname"), &LuauVM::current_call_line);
    ClassDB::bind_method(D_METHOD("get_overflow_line", "chunkname"), &LuauVM::get_overflow_line);
    ClassDB::bind_method(D_METHOD("set_memory_limit", "bytes"), &LuauVM::set_memory_limit);
    ClassDB::bind_method(D_METHOD("get_memory_limit"), &LuauVM::get_memory_limit);
    ClassDB::bind_method(D_METHOD("get_memory_used"), &LuauVM::get_memory_used);
    ClassDB::bind_method(D_METHOD("set_allocation_cost", "bytes_per_unit"), &LuauVM::set_allocation_cost);
    ClassDB::bind_method(D_METHOD("get_allocation_cost"), &LuauVM::get_allocation_cost);
    ClassDB::bind_method(D_METHOD("set_instruction_cost", "instructions_per_unit"), &LuauVM::set_instruction_cost);
    ClassDB::bind_method(D_METHOD("get_instruction_cost"), &LuauVM::get_instruction_cost);
    ClassDB::bind_method(D_METHOD("set_scan_cost", "bytes_per_unit"), &LuauVM::set_scan_cost);
    ClassDB::bind_method(D_METHOD("get_scan_cost"), &LuauVM::get_scan_cost);
    ClassDB::bind_method(D_METHOD("get_fault_line", "chunkname"), &LuauVM::get_fault_line);

    _bind_passthrough_methods();

    ADD_SIGNAL(MethodInfo("stdout", PropertyInfo(Variant::STRING, "message")));
}

int metatable_object__eq(lua_State *estado) {
    Variant var1 = lua_togdobject(estado, 1);
    Variant var2 = lua_togdobject(estado, 2);
    if (var1.get_type() != Variant::Type::OBJECT && var2.get_type() != Variant::Type::OBJECT) {
        ::lua_pushboolean(estado, ::lua_equal(estado, 1, 2));
        return 1;
    }
    godot::Object *object1 = var1.operator godot::Object *();
    godot::Object *object2 = var2.operator godot::Object *();
    ::lua_pushboolean(estado, object1->get_instance_id() == object2->get_instance_id());
    return 1;
}

void LuauVM::create_metatables() {
    luaL_newmetatable("object");
    
    lua_setuserdatadtor(L, 1, object_userdata_dtor);

    ::lua_pushstring(L, "object");
    ::lua_rawsetfield(L, -2, "__type");

    ::lua_pushcfunction(L, metatable_object__eq, NULL);
    ::lua_rawsetfield(L, -2, "__eq");

    (lua_pop)(1);
}



static int godot_print(lua_State* estado) {
    LuauVM *node = lua_getnode(estado);
    node->definir_estado_ativa(estado);
    int nargs = node->lua_gettop();

    String s = String();
    for (int i = 1; i <= nargs; i++) {
        String ss;
        if (node->lua_isnumber(i) || node->lua_isstring(i)) {
            // Lua->Godot: os bytes da string Lua sao UTF-8 (fonte compilada
            // via .utf8()); decodifica explicitamente — String(const char*)
            // trataria cada byte como um codepoint Latin-1 (mojibake).
            size_t len = 0;
            const char *bytes = ::lua_tolstring(estado, i, &len);
            ss = String::utf8(bytes, (int64_t)len);
        } else {
            (node->lua_getglobal)("tostring"); // Push global "tostring"
            node->lua_pushvalue(i); // Push argument

            int err = node->lua_pcall(1, 1, 0); // Call tostring

            if (err != LUA_OK) {
                node->limpar_estado_ativa();
                lua_error(estado);
                return 0;
            }

            size_t len = 0;
            const char *bytes = ::lua_tolstring(estado, -1, &len);
            ss = String::utf8(bytes, (int64_t)len);
            (node->lua_pop)(1); // Pop tostring'ed argument
        }

        s += ss;
        if (i < nargs) s += '\t';
    }

    node->suspend_memory_limit();
    node->emit_signal("stdout", s);
    node->resume_memory_limit();
    node->limpar_estado_ativa();
    return 0;
}


int lua_loadstring(lua_State* estado)
{
    size_t l = 0;
    const char* s = luaL_checklstring(estado, 1, &l);
    const char* chunkname = luaL_optstring(estado, 2, s);

    lua_setsafeenv(estado, LUA_ENVIRONINDEX, false);

    size_t bytecode_size = 0;
    char *bytecode = luau_compile(s, l, &luau_vm_compile_options, &bytecode_size);
    if (luau_load(estado, chunkname, bytecode, bytecode_size, 0) == 0)
        return 1;

    lua_pushnil(estado);
    lua_insert(estado, -2); // put before error message
    return 2;          // return nil plus error message
}


int luaopen_base_luau(lua_State *estado) {
    int nret = luaopen_base(estado);
    ::lua_pushcfunction(estado, godot_print, "print");
    ::lua_rawsetfield(estado, LUA_GLOBALSINDEX, "print");
    ::lua_pushcfunction(estado, lua_loadstring, "loadstring");
    ::lua_rawsetfield(estado, LUA_GLOBALSINDEX, "loadstring");
    return nret;
}


static const luaL_Reg lualibs[] = {
    {"", luaopen_base_luau},
    {LUA_COLIBNAME, luaopen_coroutine},
    {LUA_TABLIBNAME, luaopen_table},
    {LUA_OSLIBNAME, luaopen_os},
    {LUA_STRLIBNAME, luaopen_string},
    {LUA_MATHLIBNAME, luaopen_math},
    {LUA_VECLIBNAME, luaopen_vector},
    {LUA_DBLIBNAME, luaopen_debug},
    {LUA_UTF8LIBNAME, luaopen_utf8},
    {LUA_BITLIBNAME, luaopen_bit32},
    // {LUA_BUFFERLIBNAME, luaopen_buffer},
    {LUA_INTLIBNAME, luaopen_integer},
    {NULL, NULL},
};


void LuauVM::open_libraries(const Array &libraries) {
    const luaL_Reg* lib = lualibs;
    for (; lib->func; lib++)
    {
        if (!libraries.has(lib->name))
            continue;
        lua_pushcfunction(L, lib->func, NULL);
        lua_pushstring(lib->name);
        lua_call(1, 0);
    }
}

void LuauVM::open_all_libraries() {
    const luaL_Reg* lib = lualibs;
    for (; lib->func; lib++)
    {
        lua_pushcfunction(L, lib->func, NULL);
        lua_pushstring(lib->name);
        lua_call(1, 0);
    }
}


int64_t LuauVM::get_memory_usage_bytes() {
    return lua_gc(LUA_GCCOUNTB, 0) + 1024 * lua_gc(LUA_GCCOUNT, 0);
}

void LuauVM::definir_estado_ativa(lua_State *s) {
    estado_ativa = s;
}

void LuauVM::limpar_estado_ativa() {
    estado_ativa = nullptr;
}

// --- Watchdog ColonyLUA -----------------------------------------------------
// Instala um callback de interrupção nos safepoints do Luau (back edge de
// loop, call/ret, gc). Cada disparo consome 1 unidade do orçamento; sem isso,
// um "while true do end" no script do jogador travaria o motor.

// O vigia fica instalado depois do estouro: enquanto o orcamento estiver
// esgotado, TODO safepoint levanta o erro de novo. Assim nenhum pcall, handler
// de xpcall ou corrotina consegue capturar o estouro e continuar rodando sem
// medicao. So set_instruction_budget/reset_instruction_budget liberam a VM.
void LuauVM::install_watchdog() {
    lua_Callbacks *cb = lua_callbacks(L);
    cb->userdata = this;
    cb->interrupt = &LuauVM::watchdog_interrupt;
}

void LuauVM::set_instruction_budget(int64_t budget) {
    instruction_budget = budget;
    reset_instruction_budget();
}

void LuauVM::reset_instruction_budget() {
    instructions_left = instruction_budget;
    allocation_debt = 0;
    overflow_allocated = 0;
    scan_debt = 0;
    gdluau_scan_pending = 0;
    gdluau_scan_exhausted = false;
    overflow_trace.clear();
    overflow_recorded = false;
    deferred_mark = -1;
    run_cursor = gdluau::RunCursor();
    positions.clear();
    refresh_scan_allowance();
    install_watchdog();
}

int64_t LuauVM::get_instructions_left() {
    return instructions_left;
}

void LuauVM::watchdog_interrupt(lua_State *LL, int gc) {
    if (gc >= 0)
        return; // passo do coletor de lixo, não é safepoint de código
    LuauVM *vm = static_cast<LuauVM *>(lua_callbacks(LL)->userdata);
    if (vm == nullptr)
        return;
    // A safepoint after the budget ran out raises: the native call that may have
    // used the allocation slack is over, and the error itself must allocate.
    if (vm->instructions_left < 0)
        vm->overflow_allocated = 0;
    lua_rawcheckstack(LL, 2); // espaço para a string de erro
    // String work since the last safepoint is charged first: when it spent the
    // budget, the error belongs to the code before this point (deferred_mark).
    vm->drain_scan(nullptr);
    // A safepoint closing a long straight-line run costs one unit per
    // instruction_cost instructions of it.
    int64_t run = gdluau::advance_run(LL, vm->run_cursor, vm->positions);
    int64_t cost = 1;
    if (vm->instruction_cost > 0 && run > vm->instruction_cost)
        cost = (run + vm->instruction_cost - 1) / vm->instruction_cost;
    if (vm->instructions_left >= 0) {
        vm->instructions_left -= cost;
        if (vm->instructions_left >= 0) {
            vm->refresh_scan_allowance();
            return;
        }
    }
    vm->raise_overflow(LL);
}

void LuauVM::raise_overflow(lua_State *LL) {
    if (!overflow_recorded) {
        // Primeiro estouro: guarda as linhas em execução antes do unwind.
        overflow_recorded = true;
        positions.frozen = true;
        record_overflow_trace(LL);
    }
    gdluau_scan_allowance = 0;
    // Orçamento esgotado: levanta o erro neste e em todo safepoint seguinte.
    luaL_error(LL, "orcamento de instrucoes estourado (loop sem acao?)");
}

void LuauVM::charge_deferred(int64_t units, lua_State *at) {
    if (units <= 0)
        return;
    bool had_budget = instructions_left >= 0;
    instructions_left -= units;
    if (had_budget && instructions_left < 0 && deferred_mark < 0 && !overflow_recorded) {
        if (at != nullptr) {
            // The work is happening now: its lines are the ones running. The
            // error itself is raised at the next safepoint.
            overflow_recorded = true;
            positions.frozen = true;
            record_overflow_trace(at);
        } else {
            deferred_mark = positions.count;
        }
    }
    refresh_scan_allowance();
}

bool LuauVM::drain_scan(lua_State *at) {
    int64_t pending = gdluau_scan_pending;
    bool exhausted = gdluau_scan_exhausted;
    gdluau_scan_pending = 0;
    gdluau_scan_exhausted = false;
    if (scan_cost > 0) {
        scan_debt += pending;
        charge_deferred(scan_debt / scan_cost, at);
        scan_debt %= scan_cost;
        // Work was skipped because the budget could not pay for it: the script
        // must not go on past this point.
        if (exhausted && instructions_left >= 0)
            charge_deferred(instructions_left + 1, at);
    }
    return instructions_left < 0;
}

void LuauVM::refresh_scan_allowance() {
    if (scan_cost <= 0) {
        gdluau_scan_allowance = INT64_MAX;
        return;
    }
    if (instructions_left <= 0) {
        gdluau_scan_allowance = 0;
        return;
    }
    int64_t bytes = instructions_left > INT64_MAX / scan_cost ? INT64_MAX : instructions_left * scan_cost;
    bytes -= scan_debt + gdluau_scan_pending;
    gdluau_scan_allowance = bytes > 0 ? bytes : 0;
}

void LuauVM::scan_hook(lua_State *LL) {
    LuauVM *vm = static_cast<LuauVM *>(lua_callbacks(LL)->userdata);
    if (vm == nullptr)
        return;
    if (vm->drain_scan(LL)) {
        vm->overflow_allocated = 0; // as in watchdog_interrupt: this raise ends the call
        lua_rawcheckstack(LL, 2);
        vm->raise_overflow(LL);
    }
}

// Interning a string spent the budget: charge it now and note the lines running
// (the error is raised at the next safepoint; raising here is not safe).
void LuauVM::scan_note(lua_State *LL) {
    LuauVM *vm = static_cast<LuauVM *>(lua_callbacks(LL)->userdata);
    if (vm != nullptr)
        vm->drain_scan(LL);
}

void LuauVM::set_instruction_cost(int64_t instructions_per_unit) {
    instruction_cost = instructions_per_unit > 0 ? instructions_per_unit : 0;
}

int64_t LuauVM::get_instruction_cost() {
    return instruction_cost;
}

void LuauVM::set_scan_cost(int64_t bytes_per_unit) {
    scan_cost = bytes_per_unit > 0 ? bytes_per_unit : 0;
    scan_debt = 0;
    refresh_scan_allowance();
}

int64_t LuauVM::get_scan_cost() {
    return scan_cost;
}

// --- Teto de heap e custo de alocacao (ColonyLUA) ----------------------------
// O alocador da VM chama may_grow antes de crescer um bloco e account_resize
// depois. Liberar ou encolher nunca falha. Um nullptr do alocador vira o erro
// Lua "not enough memory", capturavel como qualquer erro.

void LuauVM::set_memory_limit(int64_t bytes) {
    memory_limit = bytes > 0 ? (size_t)bytes : 0;
}

int64_t LuauVM::get_memory_limit() {
    return (int64_t)memory_limit;
}

int64_t LuauVM::get_memory_used() {
    return (int64_t)memory_used;
}

void LuauVM::set_allocation_cost(int64_t bytes_per_unit) {
    allocation_cost = bytes_per_unit > 0 ? bytes_per_unit : 0;
    allocation_debt = 0;
}

int64_t LuauVM::get_allocation_cost() {
    return allocation_cost;
}

void LuauVM::suspend_memory_limit() {
    memory_limit_suspended++;
}

void LuauVM::resume_memory_limit() {
    if (memory_limit_suspended > 0)
        memory_limit_suspended--;
}

bool LuauVM::may_grow(size_t osize, size_t nsize) {
    if (nsize <= osize || memory_limit == 0 || memory_limit_suspended > 0)
        return true;
    if (instructions_left < 0) {
        // The budget ran out inside a native call: see OVERFLOW_ALLOCATION_SLACK.
        if (overflow_allocated + (nsize - osize) > OVERFLOW_ALLOCATION_SLACK)
            return false;
        overflow_allocated += nsize - osize;
    }
    return memory_used - osize + nsize <= memory_limit;
}

// Real bytes held (pages included), for the heap cap.
void LuauVM::account_resize(size_t osize, size_t nsize) {
    memory_used = memory_used - osize + nsize;
}

// Luau calls this after every allocation with the size it asked for (not the
// allocator's pages), so the charge is the same in every run. An error cannot
// be raised here: the overflow is raised at the next safepoint, and the lines
// running now (the allocating ones) are recorded for get_overflow_line.
void LuauVM::on_allocate(lua_State *LL, size_t osize, size_t nsize) {
    if (nsize <= osize)
        return;
    LuauVM *vm = static_cast<LuauVM *>(lua_callbacks(LL)->userdata);
    if (vm == nullptr || vm->allocation_cost <= 0)
        return;
    vm->allocation_debt += (int64_t)(nsize - osize);
    if (vm->allocation_debt >= vm->allocation_cost) {
        int64_t units = vm->allocation_debt / vm->allocation_cost;
        vm->allocation_debt %= vm->allocation_cost;
        vm->charge_deferred(units, LL);
    }
}

// Pilha (chunk, linha) do estado que estourou, do topo para baixo. Lida depois
// por get_overflow_line, quando a pilha Lua já foi desfeita.
void LuauVM::record_overflow_trace(lua_State *LL) {
    overflow_trace.clear();
    lua_Debug ar;
    for (int lvl = 0; lvl < OVERFLOW_TRACE_DEPTH; lvl++) {
        memset(&ar, 0, sizeof(ar));
        if (lua_getinfo(LL, lvl, "sl", &ar) == 0)
            break;
        if (ar.currentline > 0 && ar.source != nullptr)
            overflow_trace.push_back(std::make_pair(std::string(ar.source), (int64_t)ar.currentline));
    }
}

// Linha do chunk `chunkname` que rodava no último estouro do orçamento, ou -1
// (sem estouro desde a última (re)definição do orçamento, ou chunk ausente).
int64_t LuauVM::get_overflow_line(const String &chunkname) {
    const CharString alvo_utf8 = chunkname.utf8();
    if (deferred_mark >= 0) {
        int64_t line = gdluau::ring_line(positions, deferred_mark, alvo_utf8.get_data());
        if (line > 0)
            return line;
    }
    const std::string alvo(alvo_utf8.get_data());
    for (const auto &frame : overflow_trace) {
        if (frame.first == alvo)
            return frame.second;
    }
    return -1;
}

int64_t LuauVM::get_fault_line(const String &chunkname) {
    const CharString alvo_utf8 = chunkname.utf8();
    return gdluau::ring_line(positions, positions.count, alvo_utf8.get_data());
}

// Linha em execução no chunk do jogador (source == chunkname), para o
// realce da linha na janela de script. Procura do topo da pilha para baixo.
int64_t LuauVM::current_call_line(const String &chunkname) {
    lua_Debug ar;
    // Mantém o CharString vivo durante o laço (o temporário de utf8()
    // morreria no fim da instrução e deixaria o ponteiro solto).
    const CharString alvo_utf8 = chunkname.utf8();
    const char *alvo = alvo_utf8.get_data();
    for (int lvl = 1; lvl <= 20; lvl++) {
        memset(&ar, 0, sizeof(ar));
        if (lua_getinfo(L, lvl, "sl", &ar) == 0)
            break;
        if (ar.currentline > 0 && ar.source != nullptr && strcmp(ar.source, alvo) == 0)
            return ar.currentline;
    }
    return -1;
}


int LuauVM::load_string(const String &code, const String &chunkname) {
    auto utf8 = code.utf8();
    auto source = utf8.get_data();
    size_t bytecode_size = 0;
    char *bytecode = luau_compile(source, strlen(source), &luau_vm_compile_options, &bytecode_size);
    if (bytecode == nullptr)
        return -1;
    
    int status = luau_load(L, chunkname.utf8().get_data(), bytecode, bytecode_size, 0);
    std::free(bytecode);
    return status;
}

int LuauVM::do_string(const String &code, const String &chunkname) {
    int status = load_string(code, chunkname);
    if (status != LUA_OK)
        return status;
    status = lua_pcall(0, LUA_MULTRET, 0);
    return status;
}

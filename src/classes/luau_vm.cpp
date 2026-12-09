#include <classes/luau_vm.h>

#include <cstdlib>
#include <cstring>
#include <godot_cpp/variant/utility_functions.hpp>
#include <godot_cpp/variant/variant.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/classes/node.hpp>
#include <utils.h>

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
    instructions_left = budget;
    allocation_debt = 0;
    overflow_trace.clear();
    overflow_recorded = false;
    install_watchdog();
}

void LuauVM::reset_instruction_budget() {
    instructions_left = instruction_budget;
    allocation_debt = 0;
    overflow_trace.clear();
    overflow_recorded = false;
    install_watchdog();
}

int64_t LuauVM::get_instructions_left() {
    return instructions_left;
}

void LuauVM::watchdog_interrupt(lua_State *LL, int gc) {
    if (gc >= 0)
        return; // passo do coletor de lixo, não é safepoint de código
    lua_rawcheckstack(LL, 2); // espaço para lua_getnode e a string de erro
    LuauVM *vm = lua_getnode(LL);
    if (vm == nullptr)
        return;
    if (vm->instructions_left >= 0) {
        vm->instructions_left -= 1;
        if (vm->instructions_left >= 0)
            return;
    }
    if (!vm->overflow_recorded) {
        // Primeiro estouro (por safepoint ou pelo custo de alocacao): guarda
        // as linhas em execução antes do unwind.
        vm->overflow_recorded = true;
        vm->record_overflow_trace(LL);
    }
    // Orçamento esgotado: levanta o erro neste e em todo safepoint seguinte.
    luaL_error(LL, "orcamento de instrucoes estourado (loop sem acao?)");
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
    return memory_used - osize + nsize <= memory_limit;
}

// Sizes of the pages Luau's allocator (VM/src/lmem.cpp kSmallPageSize and
// kLargePageSize) takes to hold objects of up to 1 KB. A page holds objects of
// many later allocations, and whether a call needs a new page depends on what
// the GC freed before: charging pages would add noise to the cost, not
// precision. Small objects are bounded per safepoint; big ones are charged.
static const size_t LUAU_SMALL_PAGE_SIZE = 16 * 1024 - 24;
static const size_t LUAU_LARGE_PAGE_SIZE = 32 * 1024 - 24;

void LuauVM::account_resize(size_t osize, size_t nsize) {
    memory_used = memory_used - osize + nsize;
    bool page = osize == 0 && (nsize == LUAU_SMALL_PAGE_SIZE || nsize == LUAU_LARGE_PAGE_SIZE);
    if (allocation_cost > 0 && nsize > osize && !page) {
        allocation_debt += (int64_t)(nsize - osize);
        if (allocation_debt >= allocation_cost) {
            // O erro de estouro sai no proximo safepoint (o vigia levanta
            // enquanto instructions_left < 0); aqui nao se pode levantar.
            instructions_left -= allocation_debt / allocation_cost;
            allocation_debt %= allocation_cost;
        }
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
    const std::string alvo(alvo_utf8.get_data());
    for (const auto &frame : overflow_trace) {
        if (frame.first == alvo)
            return frame.second;
    }
    return -1;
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

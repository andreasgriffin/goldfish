/*
 * QEMU TCG plugin (QEMU 8.2): executions of every guest instruction, by address, written at exit to the file `out`,
 * one line per instruction: I <address hex> <executions> <disassembly, empty when QEMU is built without capstone>.
 * Argument: out=FILE. (The memory callbacks of the plugin API are not called by some QEMU 8.2 builds, so this
 * plugin counts instructions only; flash cache misses are estimated separately, from the loops of the code.)
 * Build: cc -O2 -shared -fPIC -I<dir of qemu-plugin.h> $(pkg-config --cflags glib-2.0) -o insncount.so insncount.c
 * Single vCPU (Cortex-M): counters updated inline.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

typedef struct {
    uint64_t pc, count;
    char *dis;
} insn_t;

#define TABLE (1u << 21)
static insn_t *table;
static const char *out_path = "insn.txt";

static insn_t *slot(uint64_t pc)
{
    uint64_t h = (pc * 0x9E3779B97F4A7C15ull) >> 43;
    for (;;) {
        insn_t *e = &table[h & (TABLE - 1)];
        if (!e->dis || e->pc == pc)
            return e;
        h++;
    }
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    (void)id;
    const size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        insn_t *e = slot(qemu_plugin_insn_vaddr(insn));
        if (!e->dis) {
            e->pc = qemu_plugin_insn_vaddr(insn);
            e->dis = qemu_plugin_insn_disas(insn);
        }
        qemu_plugin_register_vcpu_insn_exec_inline(insn, QEMU_PLUGIN_INLINE_ADD_U64, &e->count, 1);
    }
}

static void at_exit(qemu_plugin_id_t id, void *p)
{
    (void)id, (void)p;
    FILE *f = fopen(out_path, "w");
    if (!f)
        return;
    for (unsigned i = 0; i < TABLE; i++)
        if (table[i].dis)
            fprintf(f, "I %" PRIx64 " %" PRIu64 " %s\n", table[i].pc, table[i].count, table[i].dis);
    fclose(f);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv)
{
    (void)info;
    for (int i = 0; i < argc; i++)
        if (!strncmp(argv[i], "out=", 4))
            out_path = strdup(argv[i] + 4);
    table = calloc(TABLE, sizeof *table);
    if (!table)
        return 1;
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}

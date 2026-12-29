/* efi_guard.h */
#include "efi_guard.h"

#include "efi_file.h"
#include "efi_out.h"

/* Vendor GUID of the loader's own variables. */
static const efi_guid kMalumGuid = {
    0x6f2c1d8e, 0x4b7a, 0x4c55, {0x9a, 0x31, 0x5d, 0x0e, 0x8b, 0x42, 0xc7, 0x19}};
static const efi_guid kRtPropertiesGuid = {
    0xeb66918a, 0x7eef, 0x402a, {0x84, 0x2e, 0x93, 0x1d, 0x21, 0xc3, 0x8a, 0xe9}};

#define VARIABLE_ATTRIBUTES 7U /* non-volatile, boot service access, runtime access */

typedef efi_status (*get_variable_fn)(const char16 *name, const efi_guid *vendor, uint32_t *attributes,
                                      uint64_t *size, void *data);
typedef efi_status (*set_variable_fn)(const char16 *name, const efi_guid *vendor, uint32_t attributes,
                                      uint64_t size, const void *data);

/* EFI_RUNTIME_SERVICES: 24-byte table header, then GetVariable is the 7th and SetVariable the 9th function. */
#define RUNTIME_FN(type, index) (*(const type *)((const uint8_t *)g_st->runtime_services + 24 + 8 * (index)))

static const char16 kName[] = u"MalumDspTry";

static efi_status store(const void *data, uint64_t size) {
    return RUNTIME_FN(set_variable_fn, 8)(kName, &kMalumGuid, VARIABLE_ATTRIBUTES, size, data);
}

static int clearable(void) {
    for (uint64_t i = 0; i < g_st->number_of_table_entries; ++i) {
        const efi_configuration_table *t = &g_st->configuration_table[i];
        if (!guid_eq(&t->vendor_guid, &kRtPropertiesGuid)) continue;
        /* {uint16 version, uint16 length, uint32 RuntimeServicesSupported} */
        return mq8b_runtime_set_variable((const uint32_t *)((const uint8_t *)t->vendor_table + 4));
    }
    return mq8b_runtime_set_variable(0);
}

int mq8b_guard_begin(struct mq8b_guard *g, efi_file *root) {
    *g = (struct mq8b_guard){0};
    if (!mq8b_file_exists(root, u"\\malum\\dsp-guard")) return 0;
    if (!clearable()) {
        out("[Q8B] G1a guard off: the firmware offers no SetVariable after ExitBootServices\n");
        return 0;
    }
    uint8_t data[sizeof(struct mq8b_dsp_state)];
    uint64_t size = sizeof(data);
    const efi_status read = RUNTIME_FN(get_variable_fn, 6)(kName, &kMalumGuid, 0, &size, data);
    if (read && read != EFI_NOT_FOUND && read != EFI_BUFFER_TOO_SMALL) {
        out_status("reading the DSP marker (guard off)", read);
        return 0;
    }
    /* deleted before it counts, as trial.bin: a file that stays would ask again with every start */
    const int retry = mq8b_delete_file(root, u"\\malum\\dsp-retry");
    if (retry) out("[Q8B] G1a \\malum\\dsp-retry: the DSP marker starts over\n");
    const struct mq8b_dsp_plan plan = mq8b_dsp_guard_plan(read ? 0 : data, read ? 0 : size, retry);
    g->active = 1;
    g->decision = (uint32_t)plan.decision;
    g->hangs = plan.next.hangs;
    const efi_status st = plan.write ? store(&plan.next, sizeof(plan.next)) : EFI_SUCCESS;
    if (plan.decision == MQ8B_DSP_START) {
        if (st)
            out_status("storing the DSP marker (this start is not guarded)", st);
        else {
            g->armed = 1;
            out("[Q8B] G1a guard armed: if this start hangs, the next one leaves the DSPs off\n");
        }
        return 0;
    }
    if (st) out_status("storing the DSP marker", st);
    out(plan.decision == MQ8B_DSP_LATCHED
            ? "[Q8B] *** DSPs OFF: two DSP starts did not come through. Create \\malum\\dsp-retry to try "
              "again ***\n"
            : "[Q8B] *** DSPs OFF for this start: the last DSP start did not come through; the next one tries"
              " again ***\n");
    return 1;
}

void mq8b_guard_clear(struct mq8b_guard *g) {
    if (g->armed && !g->cleared) g->cleared = !store(0, 0);
}

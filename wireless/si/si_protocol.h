#ifndef CARPLAY_SI_HOOK_PROTOCOL_H
#define CARPLAY_SI_HOOK_PROTOCOL_H

#include <stdint.h>

/* Contract between the SI ELF graft (cave + trampolines) and si_adapter.so.
 * ABI 3 (firmware-agnostic): the on-device patcher resolves every native SI
 * address from the target unit's own smartphone_integrator binary and writes
 * a CRC32-verified struct si_cave_header at offset 0 of the R+X cave page.
 * ARM EABI, little-endian, 32-bit. */

#define SI_HOOK_MAGIC_SIG  0x58484953u  /* 'SIHX' little endian */
#ifdef SI_STAGE2
#define SI_HOOK_ABI_VER    3u
#else
#define SI_HOOK_ABI_VER    1u
#endif

#define SI_CAVE_OFF_SIG     0x00u
#define SI_CAVE_OFF_VER     0x04u

/* Slot offsets inside struct si_adapter_table. */
#define SI_SLOT_OFF_PREPARE 12u
#define SI_SLOT_OFF_CLEANUP 16u
#define SI_SLOT_OFF_JOB     20u

/* Adapter job opcodes carried in the FakeConnectDevice `method` dword. */
#define SI_JOB_OP_NOOP     0x1000u
#define SI_JOB_OP_CONTROL  0x1001u
#define SI_JOB_OP_TICK     0x1002u

#define SI_VA_CTRL_AO_ID   0x00000001u

/* Immutable header written at offset 0 of the R+X 'SIHX' cave page (ABI 3).
 * Trampolines start at CAVE_VA + 0x100. */
struct si_cave_header {
    uint32_t magic;               /* SI_HOOK_MAGIC_SIG */
    uint32_t abi_version;         /* 3 */
    uint32_t header_size;         /* sizeof(struct si_cave_header) */
    uint32_t crc32;               /* IEEE CRC-32 with this field = 0 */
    uint32_t cave_va;             /* p_vaddr of this R+X cave PT_LOAD */
    uint32_t root_va;             /* RW 4-byte root pointer in BSS tail */
    uint32_t controller_ptr;      /* CSmartphoneIntegratorController::s_pInstance */
    uint32_t registration_array;  /* CControllerInternalJobListener::s_listenerArray */
    uint32_t listener_dispatch;   /* expected listener connect thunk VA; its slot is read from execute */
    uint32_t job_alloc;           /* FakeConnectJob_allocCtor */
    uint32_t job_enqueue;         /* Mediator_enqueueJob(job, oob) */
    uint32_t job_vtable;          /* FakeConnectJob vtable address point (+8) */
    uint32_t job_delete;          /* FakeConnectJob deleting destructor */
    uint32_t publish;             /* DataProxy publish/update callback */
    uint32_t string_set_plt;      /* util::UnicodeString8::setString PLT */
    uint32_t string_dtor_plt;     /* util::UnicodeString8::~UnicodeString8 PLT */
    uint32_t record_ctor;         /* device record ctor */
    uint32_t upsert;              /* DataProxy::addUniqueID */
    uint32_t upsert_commit;       /* DataProxy::updateDeviceInfo */
    uint32_t remove_phone;        /* DataProxy::removeDevice */
    uint32_t connect_fn;          /* controller onJob_connect */
    uint32_t get_state;           /* controller getCurrentState */
    uint32_t ev_ctors[5];         /* 5 ASI child-state event constructors */
    uint32_t enum_conv;           /* ASI state enum converter */
    uint32_t handler_event;       /* MediaConnectorHandler state event helper */
    uint32_t handler_kick;        /* MediaConnectorHandler kick helper */
    uint32_t chk_app_dev;         /* connect guard 1 */
    uint32_t chk_app_ok;          /* connect guard 2 */
    uint32_t chk_dev_app;         /* connect guard 3 */
};

/* Legacy Stage-1 fallback constants (unused in Stage-2 ABI 3). */
#ifndef SI_HOOK_DEFAULT_ROOT_VA
#define SI_HOOK_DEFAULT_ROOT_VA 0x01C5E00u
#endif

#endif /* CARPLAY_SI_HOOK_PROTOCOL_H */

// xnu-10002.81.5 osfmk/ipc/ipc_voucher.c:
// ipc_create_mach_voucher_internal, ipc_execute_voucher_recipe_command,
// iv_dedup; osfmk/bank/bank.c bank_command and BANK_CREATE.
#include <mach/mach.h>
#include <mach/mach_voucher.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

struct recipe { uint32_t key, command, previous, size; };
#define CHECK(test) do { if (!(test)) { printf("voucher check failed at line %d\n", __LINE__); return 1; } } while (0)

static kern_return_t make(const void *recipes, unsigned size, mach_port_t *out) {
    return host_create_mach_voucher(mach_host_self(), (uint8_t *)recipes, size, out);
}

static kern_return_t holder(mach_port_t voucher, uint32_t *pid, unsigned capacity) {
    mach_msg_type_number_t size = capacity;
    return mach_voucher_attr_command(voucher, MACH_VOUCHER_ATTR_KEY_BANK, 1,
                                    NULL, 0, (uint8_t *)pid, &size);
}

static int roundtrip(mach_port_t voucher, int has_bank) {
    mach_port_t dest;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &dest)) return 0;
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } msg = {0};
    msg.h = (mach_msg_header_t){
        .msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MAKE_SEND, 0, MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(msg.h), .msgh_remote_port = dest, .msgh_voucher_port = voucher,
        .msgh_id = 73
    };
    if (mach_msg(&msg.h, MACH_SEND_MSG, sizeof(msg.h), 0, 0, 0, 0) ||
        mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_VOUCHER | MACH_RCV_TIMEOUT,
                 0, sizeof(msg), dest, 0, 0)) return 0;
    uint32_t pid = 0;
    int ok = MACH_PORT_VALID(msg.h.msgh_voucher_port) &&
        holder(msg.h.msgh_voucher_port, &pid, sizeof(pid)) ==
            (has_bank ? KERN_SUCCESS : KERN_INVALID_VALUE) &&
        (!has_bank || pid == (uint32_t)getpid());
    return !mach_port_deallocate(mach_task_self(), msg.h.msgh_voucher_port) &&
           !mach_port_mod_refs(mach_task_self(), dest, MACH_PORT_RIGHT_RECEIVE, -1) && ok;
}

int main(void) {
    const uint32_t bank_key = MACH_VOUCHER_ATTR_KEY_BANK;
    const uint32_t all_keys = UINT32_MAX; // MACH_VOUCHER_ATTR_KEY_ALL
    mach_port_t bank, copy, empty, another, result;
    uint32_t pid = 0;
    struct recipe create = {bank_key, 610, 0, 0}; // MACH_VOUCHER_ATTR_BANK_CREATE
    CHECK(!make(&create, sizeof(create), &bank) && MACH_PORT_VALID(bank));
    struct recipe recipe = {bank_key, MACH_VOUCHER_ATTR_COPY, bank, 0};
    CHECK(!make(&recipe, sizeof(recipe), &copy) && copy == bank);
    CHECK(!mach_port_deallocate(mach_task_self(), bank));
    CHECK(!holder(copy, &pid, sizeof(pid)) && pid == (uint32_t)getpid());

    // A zero-byte recipe is null; a nonempty recipe with no attributes is not.
    CHECK(!make(NULL, 0, &result) && result == MACH_PORT_NULL);
    recipe.previous = MACH_PORT_NULL;
    CHECK(!make(&recipe, sizeof(recipe), &empty) && MACH_PORT_VALID(empty));
    CHECK(holder(empty, &pid, 0) == KERN_NO_SPACE);
    CHECK(holder(empty, &pid, sizeof(pid)) == KERN_INVALID_VALUE);
    unsigned adoption_size = sizeof(pid);
    CHECK(!mach_voucher_attr_command(empty, bank_key, 4, NULL, 0,
                                    (uint8_t *)&pid, &adoption_size) && !pid);
    recipe.previous = empty;
    CHECK(!make(&recipe, sizeof(recipe), &another) && another == empty);
    CHECK(!mach_port_deallocate(mach_task_self(), another));

    // Null previous is a no-op, while a real empty previous clears the value.
    struct recipe chain[] = {create, {bank_key, MACH_VOUCHER_ATTR_COPY, 0, 0}};
    CHECK(!make(chain, sizeof(chain), &result) && result == copy);
    CHECK(!mach_port_deallocate(mach_task_self(), result));
    for (unsigned key = 1; key <= 2; ++key) {
        chain[1] = (struct recipe){key, MACH_VOUCHER_ATTR_COPY, empty, 0};
        CHECK(!make(chain, sizeof(chain), &result) && result == copy);
        CHECK(!mach_port_deallocate(mach_task_self(), result));
    }
    chain[1] = (struct recipe){bank_key, MACH_VOUCHER_ATTR_COPY, empty, 0};
    CHECK(!make(chain, sizeof(chain), &result) && result == empty);
    CHECK(!mach_port_deallocate(mach_task_self(), result));
    chain[1] = create;
    CHECK(!make(chain, sizeof(chain), &result) && result == copy);
    CHECK(!mach_port_deallocate(mach_task_self(), result));

    recipe = (struct recipe){all_keys, MACH_VOUCHER_ATTR_COPY, copy, 0};
    CHECK(!make(&recipe, sizeof(recipe), &result) && result == copy);
    CHECK(!mach_port_deallocate(mach_task_self(), result));
    chain[1] = (struct recipe){all_keys, MACH_VOUCHER_ATTR_COPY, empty, 0};
    CHECK(!make(chain, sizeof(chain), &result) && result == empty);
    CHECK(!mach_port_deallocate(mach_task_self(), result));

    // Validate previous before executing COPY, and reject any COPY payload.
    struct { struct recipe header; uint32_t payload; } with_data = {
        {bank_key, MACH_VOUCHER_ATTR_COPY, copy, sizeof(uint32_t)}, 42
    };
    CHECK(make(&with_data, sizeof(with_data), &result) == KERN_INVALID_ARGUMENT);
    with_data.header.previous = mach_task_self();
    CHECK(make(&with_data, sizeof(with_data), &result) == KERN_INVALID_CAPABILITY);
    with_data.header.previous = MACH_PORT_DEAD;
    CHECK(make(&with_data, sizeof(with_data), &result) == KERN_INVALID_CAPABILITY);
    CHECK(make(&with_data, sizeof(with_data) - 1, &result) == KERN_INVALID_ARGUMENT);
    recipe = (struct recipe){0, MACH_VOUCHER_ATTR_COPY, 0, 0};
    CHECK(!make(&recipe, sizeof(recipe), &result) && result == empty);
    CHECK(!mach_port_deallocate(mach_task_self(), result));
    recipe.previous = copy;
    CHECK(make(&recipe, sizeof(recipe), &result) == KERN_INVALID_ARGUMENT);
    recipe.key = 4;
    CHECK(make(&recipe, sizeof(recipe), &result) == KERN_INVALID_ARGUMENT);

    CHECK(roundtrip(empty, 0) && roundtrip(copy, 1));
    CHECK(!mach_port_deallocate(mach_task_self(), empty));
    CHECK(!mach_port_deallocate(mach_task_self(), copy));
    puts("voucher COPY: bank, empty, all, sequence, references, errors and message delivery verified");
    return 0;
}

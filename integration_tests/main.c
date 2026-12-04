/* Proves docs/INTEGRATION.md's "link against build/dist/chunky and nothing
 * else in this repo" claim: implements only the three plat_flash_*
 * functions lib/flash_port.h asks a port for, then drives real
 * flash_program()/meta_store()/bootloader_boot()/meta_load() calls through
 * the library linked in from build/dist/chunky alone. Compiled and run by
 * tests/case_lib_dist.sh with -I/-L pointed only at that directory -- no
 * -I into lib/ or anywhere else in this tree. */
#include "flash.h"
#include "bootloader.h"
#include <stdio.h>
#include <string.h>

static uint8_t g_part[FLASH_SIZE];
struct plat_flash { int dummy; };
static plat_flash_t g_handle;

void plat_flash_read(plat_flash_t *p, size_t off, void *buf, size_t len) {
    (void)p; memcpy(buf, g_part + off, len);
}
void plat_flash_write(plat_flash_t *p, size_t off, const void *buf, size_t len) {
    (void)p; memcpy(g_part + off, buf, len);
}
void plat_flash_erase(plat_flash_t *p, size_t off, size_t len) {
    (void)p; memset(g_part + off, 0xFF, len);
}

int main(void) {
    flash_t f;
    memset(g_part, 0xFF, sizeof g_part);
    flash_init(&f, &g_handle);

    identity_t id;
    memset(&id, 0xFF, sizeof id);
    id.magic = ID_MAGIC;
    if (flash_program(&f, (size_t)ID_UNIT * ERASE_SIZE, &id, sizeof id) < 0) {
        printf("flash_program(identity) failed: %s\n", f.err.msg);
        return 1;
    }

    meta_t m;
    meta_init(&m);
    if (meta_store(&f, &m) < 0) {
        printf("meta_store failed: %s\n", f.err.msg);
        return 1;
    }

    int rc = bootloader_boot(&f, NULL, NULL, NULL);
    meta_load(&f, &m);
    printf("standalone: bootloader_boot()=%d plan_state=%d active_slot=%d\n",
           rc, m.plan_state, m.active_slot);
    return rc;
}

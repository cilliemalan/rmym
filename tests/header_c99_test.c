/* Checks that the public header compiles as C99 and is usable from C (INT-C-001). */
#include <mym/mym.h>

#include <stddef.h>

mym_status create_and_destroy_from_c(void);

mym_status create_and_destroy_from_c(void) {
    mym_machine *machine = NULL;
    const mym_status status = mym_machine_create(NULL, &machine);
    mym_machine_destroy(machine);
    return status;
}

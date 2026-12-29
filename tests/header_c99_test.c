/* Checks that the public header compiles as C99 and is usable from C. */
#include <mym/mym.h>

#include <stddef.h>

mym_status create_and_destroy_from_c(void);

mym_status create_and_destroy_from_c(void) {
    mym_machine *machine = NULL;
    const mym_status status = mym_machine_create(&machine);
    mym_machine_destroy(machine);
    return status;
}

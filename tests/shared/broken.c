/* It cannot be loaded: nobody has this function (see user/dltest.c). */
extern int nobody_has_this_function(void);

int broken(void) {
    return nobody_has_this_function();
}

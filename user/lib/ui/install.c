#include "install.h"
#include "apps.h"
#include "dialog.h"
#include "libc.h"

enum install_result install_package(struct ui *ui, const char *path, char *said, size_t size) {
    char text[1200], question[1500];
    struct appsign_key by;
    uint64_t content;
    if (apps_ask((const char *const[]){ "info", path, NULL }, text, sizeof(text)) != 0) {
        dialog_message(ui, "Not a package", text);
        return INSTALL_CANCELLED;
    }
    /* Only for the question: /bin/app looks at the signature itself. */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    bool good = fd >= 0 && appsign_check(fd, APPSIGN_PACKAGE, &by, &content) == APPSIGN_GOOD;
    if (fd >= 0) close(fd);
    snprintf(question, sizeof(question), "%s\n%sInstall it %s?", text,
             good ? "" : "Only do this if you know where it comes from. ", geteuid() == 0 ? "for everyone" : "for yourself");
    if (!dialog_confirm(ui, "Install an app", question, good ? "Install" : "Install anyway")) return INSTALL_CANCELLED;
    const char *const plain[] = { "install", path, NULL }, *const all_the_same[] = { "install", "--unsigned", path, NULL };
    return apps_ask(good ? plain : all_the_same, said, size) == 0 ? INSTALL_DONE : INSTALL_FAILED;
}

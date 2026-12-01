#ifndef QXL_QUBIDE_H
#define QXL_QUBIDE_H

#include <stdio.h>

struct qxqub;

enum qxqub_command {
    QUB_UNSUPPORTED, QUB_CD, QUB_LS, QUB_LSLR, QUB_DUMP, QUB_PWD, QUB_CP,
    QUB_INFO, QUB_WR, QUB_OPEN, QUB_CLOSE, QUB_FORMAT, QUB_COMMON, QUB_QUIT
};

int qxqub_format(const char *image, const char *size, char *const *labels, int force);
struct qxqub *qxqub_open(const char *image, int writable);
void qxqub_close(struct qxqub *session);
int qxqub_execute(struct qxqub *session, enum qxqub_command command, char **args, FILE *out);
int qxqub_write_failed(const struct qxqub *session);

#endif

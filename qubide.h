#ifndef QXL_QUBIDE_H
#define QXL_QUBIDE_H

#include <stdio.h>
#include <stdint.h>
#include <time.h>

struct qxqub;

enum qxqub_command {
    QUB_UNSUPPORTED, QUB_CD, QUB_LS, QUB_LSLR, QUB_DUMP, QUB_PWD, QUB_CP,
    QUB_INFO, QUB_CONFIG, QUB_WR, QUB_TWR, QUB_INIT, QUB_MKDIR, QUB_RM, QUB_RMDIR,
    QUB_RO, QUB_RW, QUB_UNZIP, QUB_CLONE, QUB_GEOMETRY, QUB_OPEN, QUB_CLOSE, QUB_FORMAT, QUB_COMMON, QUB_QUIT
};

int qxqub_format(const char *image, const char *size, char *const *labels, int force);
struct qxqub *qxqub_open(const char *image, int writable);
void qxqub_close(struct qxqub *session);
int qxqub_execute(struct qxqub *session, enum qxqub_command command, char **args, FILE *out);
size_t qxqub_prefix_length(const struct qxqub *session);
int qxqub_check_archive(struct qxqub *session, const char *path);
int qxqub_zip_entry(struct qxqub *session, const char *name, FILE *src, uint32_t length,
                    time_t date, uint32_t data_space);
int qxqub_geometry(struct qxqub *session, const char *sectors, const char *heads, FILE *out);
int qxqub_set_mode(struct qxqub **session, int writable);
int qxqub_write_failed(const struct qxqub *session);

#endif

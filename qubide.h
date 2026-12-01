#ifndef QXL_QUBIDE_H
#define QXL_QUBIDE_H

int qxqub_format(const char *image, const char *size, char *const *labels, int force);
int qxqub_run(const char *image, int writable, const char *command, char *(*read_command)(void));

#endif

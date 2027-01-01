#ifndef RZ_TABLES_H
#define RZ_TABLES_H

#include <stdint.h>

#define RZ_TABLES_TOTAL_SIZE 105568u
#define RZ_INIT_SIZE  90112u
#define RZ_NEXT_SIZE  2048u
#define RZ_CMD_SIZE   4096u
#define RZ_H14_SIZE   8192u
#define RZ_DWORD_SIZE 384u
#define RZ_CODEC_SIZE 736u

extern uint8_t rz_tables_buf[RZ_TABLES_TOTAL_SIZE];

#define RZ_INIT  (rz_tables_buf + 0u)
#define RZ_NEXT  (rz_tables_buf + 90112u)
#define RZ_CMD   (rz_tables_buf + 92160u)
#define RZ_H14   (rz_tables_buf + 96256u)
#define RZ_DWORD (rz_tables_buf + 104448u)
#define RZ_CODEC (rz_tables_buf + 104832u)

void rz_tables_init(void);

#endif

/*  Copyright (C) 2026 Kamila Szewczyk

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, version 3.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.  */

#include "vorbis/dict.h"

#define LZ0DEC_STATIC
#define LZ0DEC_IMPLEMENTATION
#include "lz0dec_min.h"
#include "vorbis/dict_lz0.h"

const u32 VD_NBOOK = 1097, VD_NTAIL = 436, VD_NSETUP = 659;

static u32 vd_bookbits_buf[VD_NBOOK_VAL];
static u32 vd_tailbits_buf[VD_NTAIL_VAL];
static u16 vd_recipe_buf[VD_NRECIPE_VAL];
static u8 vd_data_buf[VD_NDATA_VAL];
static int vd_dict_ready = 0;

const u32 *VD_BOOKBITS = vd_bookbits_buf;
const u32 *VD_TAILBITS = vd_tailbits_buf;
const u16 *VD_RECIPE = vd_recipe_buf;
const u8 *VD_DATA = vd_data_buf;

void vd_dict_init(void) {
  if (vd_dict_ready) return;
  u8 *tmp = (u8 *)malloc(VD_BLOB_UNCOMPRESSED_SIZE);
  if (!tmp) return;
  if (lz0dec_min_ex(kVorbisDictLz0, VD_BLOB_COMPRESSED_SIZE, tmp,
                    VD_BLOB_UNCOMPRESSED_SIZE) == (int64_t)VD_BLOB_UNCOMPRESSED_SIZE) {
    size_t off = 0;
    for (u32 i = 0; i < VD_NBOOK_VAL; i++, off += 4) {
      vd_bookbits_buf[i] = rd32le(tmp + off);
    }
    for (u32 i = 0; i < VD_NTAIL_VAL; i++, off += 4) {
      vd_tailbits_buf[i] = rd32le(tmp + off);
    }
    for (u32 i = 0; i < VD_NRECIPE_VAL; i++, off += 2) {
      vd_recipe_buf[i] = rd16le(tmp + off);
    }
    memcpy(vd_data_buf, tmp + off, VD_NDATA_VAL);
    vd_dict_ready = 1;
  }
  free(tmp);
}

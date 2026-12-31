#pragma once

#include <stdio.h>
#include <stdarg.h>
#include <string>
#include <vector>
#include "WinCompat.h"

extern FILE *g_logfile;

static inline void cui_printf (const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  if (g_logfile) {
    va_list ap2;
    va_copy(ap2, ap);
    vfprintf(g_logfile, fmt, ap2);
    fflush(g_logfile);
    va_end(ap2);
  }
  vprintf(fmt, ap);
  va_end(ap);
}

class CUI : public BASEUI
{
private:
  struct LtBlockInfo {
    uint64 index;
    uint64 pos;
    uint64 raw_bytes;
    uint64 compsize;
    uint64 block_files;
    uint64 matched_files;
    bool   encrypted;
    bool   packed_counted;
    std::string compressor;
  };
  char outdir[MY_FILENAME_MAX*4];  //unicode: utf-8 encoding
  uint64 total_files, total_bytes, total_packed;
  uint64 lt_block_base;
  std::vector<LtBlockInfo> lt_blocks;
  char cur_cmd;
  int silent_mode;
public:
  void DisplayHeader (char* header);
  bool ProgressFile  (bool isdir, const char *operation, FILENAME filename, uint64 filesize);
  void EndProgress   (COMMAND *cmd);
  void EndProgress   ();
  bool AllowProcessing (char cmd, int silent, FILENAME arcname, char* comment, int cmtsize, FILENAME outdir);
  FILENAME GetOutDir();
  char AskOverwrite (FILENAME filename, uint64 size, time_t modified);

  void ListHeader (COMMAND &);
  void ListFooter (COMMAND &);
  void ListFiles (DIRECTORY_BLOCK *, COMMAND &);
};

void CUI::DisplayHeader (char* header)
{
  cui_printf ("%s", header);
}

bool CUI::ProgressFile (bool isdir, const char *operation, FILENAME filename, uint64 filesize)
{
  if (g_logfile && cur_cmd != 'p') {
    fprintf(g_logfile, isdir ? "%s %s" STR_PATH_DELIMITER "\n" : "%s %s (%llu bytes)\n",
            operation, filename, (unsigned long long)filesize);
    fflush(g_logfile);
  }
  if (cur_cmd == 'p' || silent_mode) return TRUE;
  printf (isdir?  "%s %s" STR_PATH_DELIMITER "\n"  :  "%s %s (%llu bytes)\n",
          operation, filename, (unsigned long long)filesize);
  return TRUE;
}

void CUI::EndProgress (COMMAND *cmd)
{
  if (g_logfile && cur_cmd != 'p') {
    fprintf(g_logfile, "All OK\n");
    fflush(g_logfile);
  }
  if (cur_cmd == 'p' || silent_mode || (cmd && (cmd->to_stdout || cmd->silent))) return;
  printf ("All OK");
}

void CUI::EndProgress ()
{
  if (g_logfile && cur_cmd != 'p') {
    fprintf(g_logfile, "All OK\n");
    fflush(g_logfile);
  }
  if (cur_cmd == 'p' || silent_mode) return;
  printf ("All OK");
}

FILENAME CUI::GetOutDir()
{
  return outdir;
}

bool CUI::AllowProcessing (char cmd, int silent, FILENAME arcname, char* comment, int cmtsize, FILENAME _outdir)
{
  cur_cmd = cmd;
  silent_mode = silent;
  strcpy (outdir, _outdir);
  if (cmd != 'p') {
    if (g_logfile) {
      fprintf(g_logfile, ". %s archive: %s\n",
        (cmd=='l'||cmd=='v'||cmd=='L'||cmd=='b')? "Listing" : cmd=='t' ? "Testing" : "Extracting", drop_dirname(arcname));
      if (cmtsize > 0) {
        fprintf(g_logfile, "%*.*s\n", cmtsize, cmtsize, comment);
      }
      fflush(g_logfile);
    }
    if (silent == 0) {
      printf (". %s archive: %s\n",
        (cmd=='l'||cmd=='v'||cmd=='L'||cmd=='b')? "Listing" : cmd=='t' ? "Testing" : "Extracting", drop_dirname(arcname));
      if (cmtsize>0)
#ifdef FREEARC_WIN
      {
        UINT cp = GetConsoleOutputCP();
        if (cp == CP_UTF8 || cp == 0) {
          printf("%*.*s\n", cmtsize, cmtsize, comment);
        } else {
          char *oemname = (char*) malloc(cmtsize+1);
          strncpy (oemname, comment, cmtsize);
          oemname[cmtsize] = 0;
          utf8_to_oem (oemname, oemname);
          printf ("%s\n", oemname);
          free (oemname);
        }
      }
#else
        printf("%*.*s\n", cmtsize, cmtsize, comment);
#endif
    }
  }

  return TRUE;
}

char CUI::AskOverwrite (FILENAME filename, uint64 size, time_t modified)
{
  char help[] = "Valid answers: Y - yes, N - no, A - overwrite all, S - skip all, Q - quit\n";
  again: printf ("Overwrite %s (y/n/a/s/q) ? ", filename);
  fflush (stdout);
  char answer[256];
  if (!fgets(answer, sizeof(answer), stdin)) return 'q';
  size_t len = strlen(answer);
  while (len > 0 && (answer[len - 1] == '\n' || answer[len - 1] == '\r'))
    answer[--len] = '\0';
  *answer = (char)tolower((unsigned char)*answer);
  if (len != 1 || !strchr("ynasq", *answer))  {fputs (help, stdout);  goto again;}
  if (*answer=='q') {printf ("Extraction aborted\n");  exit(1);}
  return *answer;
}


/******************************************************************************
** Реализация команды получения листинга архива *******************************
******************************************************************************/
static inline void format_mode(uint32 mode, char *buf) {
  if (S_ISLNK(mode))      buf[0] = 'l';
  else if (S_ISDIR(mode)) buf[0] = 'd';
  else if (S_ISCHR(mode)) buf[0] = 'c';
  else if (S_ISBLK(mode)) buf[0] = 'b';
  else if (S_ISFIFO(mode))buf[0] = 'p';
  else if (S_ISSOCK(mode))buf[0] = 's';
  else                    buf[0] = '-';

  buf[1] = (mode & S_IRUSR) ? 'r' : '-';
  buf[2] = (mode & S_IWUSR) ? 'w' : '-';
  buf[3] = (mode & S_ISUID) ? ((mode & S_IXUSR) ? 's' : 'S') : ((mode & S_IXUSR) ? 'x' : '-');

  buf[4] = (mode & S_IRGRP) ? 'r' : '-';
  buf[5] = (mode & S_IWGRP) ? 'w' : '-';
  buf[6] = (mode & S_ISGID) ? ((mode & S_IXGRP) ? 's' : 'S') : ((mode & S_IXGRP) ? 'x' : '-');

  buf[7] = (mode & S_IROTH) ? 'r' : '-';
  buf[8] = (mode & S_IWOTH) ? 'w' : '-';
  buf[9] = (mode & S_ISVTX) ? ((mode & S_IXOTH) ? 't' : 'T') : ((mode & S_IXOTH) ? 'x' : '-');

  buf[10] = '\0';
}

static inline bool is_encrypted_compressor(const char *c) {
  if (!c) return false;
  static const char *const kEncPrefixes[] = {"aes-", "serpent-", "blowfish-", "twofish-"};
  for (const char *p = c; *p; ) {
    for (size_t k = 0; k < sizeof(kEncPrefixes) / sizeof(kEncPrefixes[0]); k++) {
      size_t plen = strlen(kEncPrefixes[k]);
      if (strncmp(p, kEncPrefixes[k], plen) == 0)
        return true;
    }
    const char *plus = strchr(p, '+');
    if (!plus) break;
    p = plus + 1;
  }
  return false;
}

void CUI::ListHeader (COMMAND &command)
{
  if (command.cmd=='b') {
      total_files=total_bytes=total_packed=0;
      return;
  }
  if (command.cmd=='L')
      cui_printf ("  Blk          Size    CRC32  Filename [Method]\n"
                  "---------------------------------------------------------------------------------\n");
  else if (command.cmd=='l')
      cui_printf ("Date/time                  Size Filename\n"
                  "----------------------------------------\n");
  else
      cui_printf ("Date/time            Attr               Size          Packed      CRC Filename\n"
                  "---------------------------------------------------------------------------------\n");
  total_files=total_bytes=total_packed=0;
  lt_block_base=0;
  lt_blocks.clear();
}

void CUI::ListFooter (COMMAND &command)
{
  if (command.cmd=='b')
      return;
  if (command.cmd=='L') {
      bool filtered = !command.file_patterns.empty() || !command.includes.empty() ||
                      !command.excludes.empty() || !command.arcprefix.empty();
      cui_printf ("---------------------------------------------------------------------------------\n"
                  "\nSolid blocks summary:\n"
                  "  Blk            Pos           Raw        Packed   Ratio   Files Enc Method\n"
                  "---------------------------------------------------------------------------------\n");
      for (size_t i = 0; i < lt_blocks.size(); i++) {
        const LtBlockInfo &blk = lt_blocks[i];
        if (filtered && blk.matched_files == 0)
          continue;
        char ratio_buf[16];
        if (blk.raw_bytes > 0)
          snprintf (ratio_buf, sizeof(ratio_buf), "%6.2f%%", 100.0 * (double)blk.compsize / (double)blk.raw_bytes);
        else
          snprintf (ratio_buf, sizeof(ratio_buf), "    ---");
        char files_buf[32];
        if (filtered && blk.matched_files != blk.block_files)
          snprintf (files_buf, sizeof(files_buf), "%llu/%llu",
                    (unsigned long long)blk.matched_files, (unsigned long long)blk.block_files);
        else
          snprintf (files_buf, sizeof(files_buf), "%llu", (unsigned long long)blk.block_files);
        cui_printf ("%5llu %14llu %13llu %13llu %s %7s %-3s %s\n",
                    (unsigned long long)blk.index,
                    (unsigned long long)blk.pos,
                    (unsigned long long)blk.raw_bytes,
                    (unsigned long long)blk.compsize,
                    ratio_buf,
                    files_buf,
                    blk.encrypted ? "yes" : "no",
                    blk.compressor.c_str());
      }
      cui_printf ("---------------------------------------------------------------------------------\n");
      if (total_bytes > 0)
        cui_printf ("%llu files, %llu bytes, %llu compressed (%.2f%%)",
                    (unsigned long long)total_files,
                    (unsigned long long)total_bytes,
                    (unsigned long long)total_packed,
                    100.0 * (double)total_packed / (double)total_bytes);
      else
        cui_printf ("%llu files, %llu bytes, %llu compressed",
                    (unsigned long long)total_files,
                    (unsigned long long)total_bytes,
                    (unsigned long long)total_packed);
      return;
  }
  if (command.cmd=='l')
      cui_printf ("----------------------------------------\n");
  else
      cui_printf ("---------------------------------------------------------------------------------\n");
  cui_printf ("%.0lf files, %.0lf bytes, %.0lf compressed", double(total_files), double(total_bytes), double(total_packed));
}

void CUI::ListFiles (DIRECTORY_BLOCK *dirblock, COMMAND &command)
{
  int  b=0;                // current_data_block
  bool Encrypted = FALSE;  // текущий солид-блок зашифрован?
  uint64 packed=0;
  size_t dir_blk_base = lt_blocks.size();
  if (command.cmd=='L') {
    lt_blocks.reserve (dir_blk_base + (size_t)dirblock->num_of_blocks);
    for (int j = 0; j < dirblock->num_of_blocks; j++) {
      LtBlockInfo info;
      info.index = lt_block_base + (uint64)j + 1;
      info.pos = (uint64)dirblock->data_block[j].pos;
      info.raw_bytes = 0;
      info.compsize = (uint64)dirblock->data_block[j].compsize;
      info.block_files = 0;
      info.matched_files = 0;
      const char *mc = dirblock->data_block[j].compressor;
      info.compressor = (mc && mc[0]) ? mc : "storing";
      info.encrypted = is_encrypted_compressor(info.compressor.c_str());
      info.packed_counted = false;
      lt_blocks.push_back(info);
    }
  }
  iterate_var (i, dirblock->total_files) {
    // Увеличим номер солид-блока если мы вышли за последний принадлежащий ему файл
    while (b + 1 < dirblock->num_of_blocks && i >= dirblock->block_end(b))
      b++;
    // Если это первый файл в солид-блоке - соберём block-related информацию
    if (i == dirblock->block_start(b))
    { // Запишем на первый файл в блоке весь его упакованный размер
      packed = dirblock->data_block[b].compsize;
      // Запомним информацию о солид-блоке для использования её со всеми файлами из этого солид-блока
      Encrypted = is_encrypted_compressor(dirblock->data_block[b].compressor);
    }

    if (command.cmd=='L' && dirblock->num_of_blocks > 0) {
      LtBlockInfo &blk = lt_blocks[dir_blk_base + (size_t)b];
      blk.raw_bytes += (uint64)dirblock->size[i];
      blk.block_files++;
    }

    if (command.accept_file (dirblock, i)) { //   Если этот файл требуется обработать
      unsigned long long filesize = dirblock->size[i];
      if (command.cmd=='b') {
        static char filename[MY_FILENAME_MAX*4];
        dirblock->fullname (i, filename);
        static MYFILE file;  file.setname (filename);
        cui_printf ("%s\n", file.displayname());
        total_files++;
        continue;
      }
      if (command.cmd=='L') {
        static char filename[MY_FILENAME_MAX*4];
        dirblock->fullname (i, filename);
        static MYFILE file;  file.setname (filename);
        const char *mth = dirblock->issymlink[i] ? "symlink"
                        : dirblock->isdir[i]     ? "dir"
                        : (dirblock->data_block[b].compressor && dirblock->data_block[b].compressor[0]
                           ? dirblock->data_block[b].compressor : "storing");
        uint64 blk_idx = (dirblock->num_of_blocks > 0) ? lt_blocks[dir_blk_base + (size_t)b].index : 0;
        if (dirblock->issymlink[i])
          cui_printf ("%5llu         -lnk- %08x%c", (unsigned long long)blk_idx, dirblock->crc[i], Encrypted? '*':' ');
        else if (dirblock->isdir[i])
          cui_printf ("%5llu         -dir- %08x%c", (unsigned long long)blk_idx, dirblock->crc[i], Encrypted? '*':' ');
        else
          cui_printf ("%5llu %13llu %08x%c", (unsigned long long)blk_idx, filesize, dirblock->crc[i], Encrypted? '*':' ');

        if (dirblock->issymlink[i] && dirblock->symlink_target[i] && dirblock->symlink_target[i][0])
          cui_printf ("%s -> %s [%s]\n", file.displayname(), dirblock->symlink_target[i], mth);
        else
          cui_printf ("%s [%s]\n", file.displayname(), mth);

        total_files++;
        total_bytes += filesize;
        if (dirblock->num_of_blocks > 0) {
          LtBlockInfo &blk = lt_blocks[dir_blk_base + (size_t)b];
          blk.matched_files++;
          if (!blk.packed_counted) {
            total_packed += blk.compsize;
            blk.packed_counted = true;
          }
        }
        continue;
      }

      char timestr[100];  FormatDateTime (timestr, 100, dirblock->time[i]);

      char modestr[16];
      format_mode (dirblock->mode[i], modestr);

      if (command.cmd=='l') {
        if (dirblock->issymlink[i])
          cui_printf ("%s       -lnk-", timestr);
        else if (dirblock->isdir[i])
          cui_printf ("%s       -dir-", timestr);
        else
          cui_printf ("%s %11.0lf", timestr, double(filesize));
      } else {
        cui_printf ("%s %s %15.0lf %15.0lf %08x", timestr, modestr, double(filesize), double(packed), dirblock->crc[i]);
      }
      cui_printf ("%c", Encrypted? '*':' ');

      // Print filename using console encoding
      static char filename[MY_FILENAME_MAX*4];
      dirblock->fullname (i, filename);
      static MYFILE file;  file.setname (filename);
      if (dirblock->issymlink[i] && dirblock->symlink_target[i] && dirblock->symlink_target[i][0])
        cui_printf ("%s -> %s\n", file.displayname(), dirblock->symlink_target[i]);
      else
        cui_printf ("%s\n", file.displayname());

      total_files++;
      total_bytes  += filesize;
      total_packed += packed;    packed = 0;
    }
  }
  if (command.cmd=='L')
    lt_block_base += (uint64)dirblock->num_of_blocks;
}


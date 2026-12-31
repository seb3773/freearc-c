// to do: отбор файлов по именам ("name" или "dir/name"),
//        дешифрование данных/заголовка
//        добавление ".arc", listfiles/-ap/-kb

// Обработка сбоев при распаковке архива
#undef  ON_CHECK_FAIL
#define ON_CHECK_FAIL()   UnarcQuit()
void UnarcQuit();

// Доступ к структуре архива, парсингу командной строки и выполнению операций над архивом
#include "ArcStructure.h"
#include "WinCompat.h"
#include "ArcCommand.h"
#include "ArcProcess.h"

#ifdef FREEARC_SFX_MINI
void ppmd_release_thread_arenas(void) {}
void SetEncryptionRuntimeDecompLimit(uint64) {}
uint64 GetEncryptionRuntimeDecompLimit(void) { return 0; }
extern "C" void ClearEncryptionKdfCache(void) {}
extern "C" void FreeExternalCompressorBatches(void) {}

extern "C" int InjectDecryptionKeyEx(char *method, const char *password, size_t pwd_len, char *out_method) {
  (void)password; (void)pwd_len;
  if (!method || !out_method) return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  if (strncmp(method, "aes-", 4) == 0 || strncmp(method, "serpent-", 8) == 0 ||
      strncmp(method, "blowfish-", 9) == 0 || strncmp(method, "twofish-", 8) == 0) {
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  }
  snprintf(out_method, MAX_METHOD_STRLEN, "%s", method);
  return FREEARC_OK;
}
extern "C" int InjectDecryptionKey(char *method, char *password, char *out_method) {
  return InjectDecryptionKeyEx(method, password, password ? strlen(password) : 0, out_method);
}
#endif

// Экстренный выход из программы в случае ошибки
void UnarcQuit()
{
  CurrentProcess->quit(FREEARC_ERRCODE_GENERAL);
}

#include "CUI.h"
#ifdef FREEARC_INSTALLER
#  include "SfxInstaller.h"
SfxInstallerUI UI;
#elif defined(FREEARC_GUI)
#  include "SfxGui.h"
SfxGuiUI UI;
#else
CUI UI;
#endif
FILE *g_logfile = NULL;

int main (int argc, char *argv[])
{
#ifdef _WIN32
  WinUtf8CliGuard win_cli_guard(argc, argv);
#endif
  COMMAND command (argc, argv);    // Parse command first
#ifdef FREEARC_GUI
  if (command.ok && !command.to_stdout && !command.silent &&
      (command.cmd == 'x' || command.cmd == 'e')) {
    int gui_rc = sfx_gui_main_run(command);
    if (gui_rc != -2) {
      if (g_logfile) {
        fclose(g_logfile);
        g_logfile = NULL;
      }
      return gui_rc;
    }
  }
#endif
  if (command.ok && !command.to_stdout)
    setvbuf (stdout, NULL, _IOFBF, 65536);  // Avoid per-printf flush/write syscalls across thousands of files
  if (command.ok && !command.to_stdout && !command.silent && command.cmd != 'b')
    UI.DisplayHeader (HEADER1 NAME);
  if (command.ok)                  // If parsing succeeded
    PROCESS (&command, &UI);       // Execute command
  if (command.ok && !command.to_stdout && !command.silent && command.cmd != 'b')
    cui_printf ("\n");
  fflush (stdout);
  int exit_rc = (command.ok || command.is_help) ? EXIT_SUCCESS : FREEARC_EXIT_ERROR;
#ifdef FREEARC_INSTALLER
  if (command.ok) {
    int inst_rc = sfx_installer_finalize(command);
    if (inst_rc != 0) exit_rc = inst_rc;
  } else {
    sfx_installer_finalize(command);
  }
#endif
  if (g_logfile) {
    fclose(g_logfile);
    g_logfile = NULL;
  }
  return exit_rc;
}

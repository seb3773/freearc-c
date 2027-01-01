#include <vector>
#include <stdio.h>
#include <string.h>
#include <string>
extern "C" {
#include "C_External.h"
}

static std::vector<char *> g_ext_alloc_strs;
static std::vector<EXTERNAL_METHOD *> g_ext_alloc_batches;
static bool g_ext_builtins_frozen = false;
static size_t g_ext_builtin_strs = 0;
static size_t g_ext_builtin_batches = 0;
extern "C" void FreeExternalCompressorBatches(void) {
  if (!g_ext_builtins_frozen) {
    g_ext_builtins_frozen = true;
    g_ext_builtin_strs = g_ext_alloc_strs.size();
    g_ext_builtin_batches = g_ext_alloc_batches.size();
    return;
  }
  for (size_t i = g_ext_builtin_strs; i < g_ext_alloc_strs.size(); i++) free(g_ext_alloc_strs[i]);
  g_ext_alloc_strs.resize(g_ext_builtin_strs);
  for (size_t i = g_ext_builtin_batches; i < g_ext_alloc_batches.size(); i++) delete[] g_ext_alloc_batches[i];
  g_ext_alloc_batches.resize(g_ext_builtin_batches);
}

static std::string escape_ext_cmd_unix (const char *cmd)
{
  std::string cmd_esc;
  bool in_sq = false, in_dq = false;
  for (const char *q = cmd; *q; q++) {
    if (in_sq) {
      if (*q == '\'') in_sq = false;
      cmd_esc.push_back(*q);
    } else if (*q == '\\' && q[1] != '\0') {
      cmd_esc.push_back(q[0]);
      cmd_esc.push_back(q[1]);
      q++;
    } else if (*q == '"') {
      in_dq = !in_dq;
      cmd_esc.push_back(*q);
    } else if (*q == '\'' && !in_dq) {
      in_sq = true;
      cmd_esc.push_back(*q);
    } else if (q[0] == '$' && q[1] == '$') {
      cmd_esc += "\\$\\$";
      q++;
    } else {
      cmd_esc.push_back(*q);
    }
  }
  return cmd_esc;
}

static std::string strip_stdio_tokens (const char *cmd, bool *use_stdin, bool *use_stdout)
{
  *use_stdin = false;
  *use_stdout = false;
  std::string out;
  bool in_sq = false, in_dq = false;
  for (const char *q = cmd; *q; ) {
    if (!in_sq && !in_dq && strncmp (q, "<stdin>", 7) == 0) {
      *use_stdin = true;
      q += 7;
      if (!out.empty() && out[out.size()-1] == ' ' && *q == ' ') q++;
      continue;
    }
    if (!in_sq && !in_dq && strncmp (q, "<stdout>", 8) == 0) {
      *use_stdout = true;
      q += 8;
      if (!out.empty() && out[out.size()-1] == ' ' && *q == ' ') q++;
      continue;
    }
    if (in_sq) {
      if (*q == '\'') in_sq = false;
    } else if (*q == '\\' && q[1] != '\0') {
      out.push_back(*q++);
      out.push_back(*q++);
      continue;
    } else if (*q == '"') {
      in_dq = !in_dq;
    } else if (*q == '\'') {
      in_sq = true;
    }
    out.push_back(*q++);
  }
  while (!out.empty() && (out[out.size()-1] == ' ' || out[out.size()-1] == '\t'))
    out.resize (out.size()-1);
  return out;
}

struct ExtStdioCtx {
  CALLBACK_FUNC *callback;
  void *auxdata;
  bool has_prefix;
  BYTE prefix_byte;
  bool header_sent;
  bool send_header;
  bool is_compressing;
  uint64 in_bytes;
  uint64 out_bytes;
};

static int ext_stdio_read_cb (void *vctx, void *buf, int size)
{
  ExtStdioCtx *c = (ExtStdioCtx *)vctx;
  if (size <= 0) return 0;
  BYTE *p = (BYTE *)buf;
  int off = 0;
  if (c->has_prefix) {
    p[0] = c->prefix_byte;
    c->has_prefix = false;
    c->in_bytes += 1;
    off = 1;
    if (size == 1) return 1;
  }
  int n = c->callback ("read", p + off, size - off, c->auxdata);
  if (n < 0) return (off > 0) ? off : n;
  c->in_bytes += (uint64)n;
  return off + n;
}

static int ext_stdio_write_cb (void *vctx, const void *buf, int size)
{
  ExtStdioCtx *c = (ExtStdioCtx *)vctx;
  if (size <= 0) return 0;
  if (c->send_header && !c->header_sent) {
    BYTE h = 1;
    int hrc = c->callback ("write", &h, 1, c->auxdata);
    if (hrc != 1) return (hrc < 0) ? hrc : FREEARC_ERRCODE_WRITE;
    c->header_sent = true;
  }
  int w = c->callback ("write", (void *)buf, size, c->auxdata);
  if (w != size) return (w < 0) ? w : FREEARC_ERRCODE_WRITE;
  c->out_bytes += (uint64)size;
  return 0;
}

static int external_program_stdio (bool IsCompressing, CALLBACK_FUNC *callback, void *auxdata,
                                   char *infile_basename, char *outfile_basename,
                                   const char *cmd_clean, bool use_stdin, bool use_stdout,
                                   char *method, int header, double *addtime)
{
  int x = 0;
  bool useHeader = (header != 0) && !strequ (method, "tempfile");
  BYTE runCmd = 1;
  bool has_prefix = false;
  BYTE prefix_byte = 0;

  if (!IsCompressing && useHeader) {
    int r = callback ("read", &runCmd, 1, auxdata);
    if (r == 0) return 0;
    if (r != 1) return (r < 0) ? r : FREEARC_ERRCODE_READ;
    if (runCmd != 0 && runCmd != 1) {
      has_prefix = true;
      prefix_byte = runCmd;
      runCmd = 1;
    }
  }

  // Stored/uncompressed passthrough (header == 1 and flag == 0) or empty command
  if (!*cmd_clean || !runCmd) {
    BYTE *Buf = (BYTE *) malloc_msg (LARGE_BUFFER_SIZE);
    if (IsCompressing && useHeader) {
      BYTE h = 0;
      checked_write (&h, 1);
    }
    if (has_prefix) { checked_write (&prefix_byte, 1); }
    while ((x = callback ("read", Buf, LARGE_BUFFER_SIZE, auxdata)) > 0) {
      checked_write (Buf, x);
    }
finished:
    FreeAndNil (Buf);
    return x;
  }

  MYDIR t;
  const char *workdir = NULL;
  if (!use_stdin || !use_stdout) {
    if (!t.create_tempdir()) return FREEARC_ERRCODE_WRITE;
    workdir = t.filename;
  }
  MYFILE infile;
  MYFILE outfile;
  if (!use_stdin) {
    infile.SetBaseDir (t.utf8name);
    infile.setname (infile_basename);
    infile.mark_as_temporary();
    infile.remove();
    if (!infile.tryOpen (WRITE_MODE)) return FREEARC_ERRCODE_WRITE;
    BYTE *Buf = (BYTE *) malloc_msg (LARGE_BUFFER_SIZE);
    if (has_prefix) {
      outfile.setname ("data7777");
      if (write (infile.handle, &prefix_byte, 1) != 1) { FreeAndNil (Buf); return FREEARC_ERRCODE_WRITE; }
      has_prefix = false;
    }
    while ((x = callback ("read", Buf, LARGE_BUFFER_SIZE, auxdata)) > 0) {
      if (write (infile.handle, Buf, x) != x) { x = FREEARC_ERRCODE_WRITE; break; }
    }
    FreeAndNil (Buf);
    infile.close();
    if (x) return x;
  }
  if (!use_stdout) {
    outfile.SetBaseDir (t.utf8name);
    outfile.setname (outfile_basename);
    outfile.mark_as_temporary();
    outfile.remove();
  }

#ifndef FREEARC_WIN
  std::string cmd_exec = escape_ext_cmd_unix (cmd_clean);
  MYFILE _tcmd ((char *)cmd_exec.c_str());
#else
  MYFILE _tcmd ((char *)cmd_clean);
#endif
  ExtStdioCtx sctx;
  sctx.callback       = callback;
  sctx.auxdata        = auxdata;
  sctx.has_prefix     = has_prefix;
  sctx.prefix_byte    = prefix_byte;
  sctx.header_sent    = false;
  sctx.send_header    = (IsCompressing && useHeader);
  sctx.is_compressing = IsCompressing;
  sctx.in_bytes       = 0;
  sctx.out_bytes      = 0;

  if (IsCompressing && useHeader && !use_stdout) {
    // Written only after ExitCode == 0 below
  }
  double time0 = GetGlobalTime();
  int io_err = 0;
  int ExitCode = RunCommandStdio (_tcmd.filename, (CFILENAME)workdir,
                                  use_stdin  ? ext_stdio_read_cb  : NULL,
                                  use_stdout ? ext_stdio_write_cb : NULL,
                                  &sctx, &io_err);
#ifndef FREEARC_DLL
  printf ("\nErrorlevel=%d\n", ExitCode);
#endif
  if (addtime) *addtime += GetGlobalTime() - time0;
  if (io_err != 0) return io_err;
  if (ExitCode != 0) return IsCompressing ? FREEARC_ERRCODE_GENERAL : FREEARC_ERRCODE_INVALID_COMPRESSOR;

  if (use_stdout) {
    if (IsCompressing && useHeader && !sctx.header_sent) {
      BYTE h = 1;
      int w = callback ("write", &h, 1, auxdata);
      if (w != 1) return (w < 0) ? w : FREEARC_ERRCODE_WRITE;
    }
    return 0;
  }

  if (!outfile.tryOpen (READ_MODE))
    return IsCompressing ? FREEARC_ERRCODE_GENERAL : FREEARC_ERRCODE_INVALID_COMPRESSOR;
  if (!use_stdin) infile.remove();
  if (IsCompressing && useHeader) {
    BYTE h = 1;
    int w = callback ("write", &h, 1, auxdata);
    if (w != 1) return (w < 0) ? w : FREEARC_ERRCODE_WRITE;
  }
  QUASIWRITE (outfile.size());
  BYTE *Buf = (BYTE *) malloc_msg (LARGE_BUFFER_SIZE);
  while ((x = read (outfile.handle, Buf, LARGE_BUFFER_SIZE)) > 0) {
    int w = callback ("write", Buf, x, auxdata);
    if (w != x) { x = (w < 0) ? w : FREEARC_ERRCODE_WRITE; break; }
  }
  FreeAndNil (Buf);
  return x;
}

int external_program (bool IsCompressing, CALLBACK_FUNC *callback, void *auxdata, char *infile_basename, char *outfile_basename, char *cmd, char *method, int MinCompression, int header, double *addtime)
{
    {
        bool _use_stdin = false, _use_stdout = false;
        std::string _cmd_clean = strip_stdio_tokens (cmd, &_use_stdin, &_use_stdout);
        if (_use_stdin || _use_stdout) {
            return external_program_stdio (IsCompressing, callback, auxdata,
                                           infile_basename, outfile_basename,
                                           _cmd_clean.c_str(), _use_stdin, _use_stdout,
                                           method, header, addtime);
        }
    }

    MYDIR t;  if (!t.create_tempdir())  return FREEARC_ERRCODE_WRITE;
    MYFILE infile (t, infile_basename);   infile.mark_as_temporary();
    MYFILE outfile(t, outfile_basename);  outfile.mark_as_temporary();

    BYTE* Buf = (BYTE*) malloc_msg(LARGE_BUFFER_SIZE);    // буфер, используемый для чтения/записи данных
    int x;                                            // код, возвращённый последней операцией чтения/записи
    int ExitCode = 0;                                 // код возврата внешней программы
    bool useHeader = (header != 0) && !strequ(method,"tempfile");      // TRUE, если в начало сжатого потока записывается 0/1 - данные несжаты/сжаты

    // Перепишем входные данные во временный файл
    infile.remove();
    uint64 bytes = 0;
    BYTE runCmd = 1;
    if (!IsCompressing && useHeader)  checked_read (&runCmd, 1);
    while ( (x = callback ("read", Buf, LARGE_BUFFER_SIZE, auxdata)) > 0 )
    {
        if (!infile.isopen())  {// Не открываем файл пока не прочтём хоть сколько-нибудь данных (для решения проблем с перепаковкой солид-блоков)
            if (!infile.tryOpen(WRITE_MODE))  {x=FREEARC_ERRCODE_WRITE; break;}
        }
        if (runCmd!=0 && runCmd!=1) {            // Для совместимости со старыми версиями FreeArc, которые не добавляли 1 перед сжатыми данными (убрать из FreeArc 1.0!)
            outfile.setname("data7777");
            bytes += 1;
            if (write(infile.handle,&runCmd,1) != 1)   {x=FREEARC_ERRCODE_WRITE; break;}
            runCmd = 1;
        }
        bytes += x;
        if (write(infile.handle,Buf,x) != x)           {x=FREEARC_ERRCODE_WRITE; break;}
    }
    FreeAndNil(Buf);
    infile.close();
    if (x)  return x;   // Если при чтении/записи произошла ошибка - выходим

    // Если cmd пусто - диск используется просто для буферизации данных перед дальнейшим сжатием.
    // Если runCmd==0 - данные были скопированы без сжатия
    outfile.remove();
    if (*cmd && runCmd) {
    	char temp[30];
#ifndef FREEARC_DLL
        printf ("\n%s %s bytes with %s\n", IsCompressing? "Compressing":"Unpacking", show3(bytes,temp), cmd);
#endif
#ifndef FREEARC_WIN
        std::string cmd_esc = escape_ext_cmd_unix(cmd);
        MYFILE _tcmd((char*)cmd_esc.c_str());
#else
        MYFILE _tcmd(cmd); // utf8->utf16 conversion
#endif
        double time0 = GetGlobalTime();
        ExitCode = RunCommand (_tcmd.filename, t.filename, TRUE);
#ifndef FREEARC_DLL
        printf ("\nErrorlevel=%d\n", ExitCode);
#endif
        if (addtime)  *addtime += GetGlobalTime() - time0;
    } else {
        infile.rename (outfile);
    }

    // Откроем выходной файл, если команда завершилась успешно и его можно открыть
    if(ExitCode==0)    outfile.tryOpen (READ_MODE);
    if (outfile.isopen()) {
        infile.remove();
        BYTE compressed[1] = {1};
        if (IsCompressing && useHeader)     checked_write(compressed,1);
    } else {
        if (IsCompressing && !useHeader)    return FREEARC_ERRCODE_GENERAL;
        outfile.remove();
        if (!IsCompressing)                 return FREEARC_ERRCODE_INVALID_COMPRESSOR;
        infile.rename (outfile);
        if (!outfile.tryOpen (READ_MODE))   return FREEARC_ERRCODE_READ;
        BYTE uncompressed[1] = {0};
        if (IsCompressing)                  checked_write(uncompressed,1);
    }

    // Прочитаем выходные данные из файла
    QUASIWRITE (outfile.size());
    Buf = (BYTE*) malloc_msg(LARGE_BUFFER_SIZE);
    while ((x = read (outfile.handle, Buf, LARGE_BUFFER_SIZE)) > 0)
    {
        checked_write (Buf, x);
    }
finished:
    FreeAndNil(Buf);
    return x;         // 0, если всё в порядке, и код ошибки иначе
}


/*-------------------------------------------------*/
/* Реализация класса EXTERNAL_METHOD               */
/*-------------------------------------------------*/

char *prepare_cmd (EXTERNAL_METHOD *p, char *cmd)
{
    // Replace "{options}" or "{-option }" in packcmd with string like "-m48 -r1 " (for "pmm:m48:r1" method string)
    char *OPTIONS_STR = "{options}",  *OPTION_STR = "option";
    char OPTIONS_START = '{',  OPTIONS_END = '}';

    // Params of option template in cmd line
    char before[MAX_METHOD_STRLEN] = "-";
    char after[MAX_METHOD_STRLEN]  =  " ";
    char *replaced = strstr (cmd, OPTIONS_STR);
    int  how_many  = strlen (OPTIONS_STR);

    // If there is no "{options}" in cmd - look for "{...option...}"
    if (!replaced)
    {
        // search for '{'
        for (char *p1 = cmd; *p1; p1++)
        {
            if (*p1 == OPTIONS_START)
            {
                // search for '}'
                char *p2 = p1, *p12 = NULL;
                for (; *p2; p2++)
                {
                    if (*p2 == OPTIONS_END)  break;
                    if (start_with(p2, OPTION_STR))  p12 = p2;
                }
                // if we have "option" inside of "{...}"
                if (*p2==OPTIONS_END && p12)
                {
                    // Save strings before and after "option" and how many chars in cmd to replace
                    strncopy (before, p1+1, p12-p1-1 + 1);
                    strncopy (after,  p12+strlen(OPTION_STR), p2-p12-strlen(OPTION_STR) + 1);
                    replaced = p1;
                    how_many = p2-p1+1;
                    break;
                }
            }
        }
    }

    // If we found any option template in cmd
    if (replaced)
    {
        // Collect in param_str options in cmd format, rejecting shell metacharacters
        std::string param_str;
        for (char **opt = p->options; *opt; opt++)
        {
            for (const unsigned char *s = (const unsigned char *)*opt; *s; s++)
            {
                unsigned char ch = *s;
                if (ch < 0x20u || ch == 0x7fu ||
                    ch == ';' || ch == '|' || ch == '&' || ch == '$' ||
                    ch == '`' || ch == '(' || ch == ')' || ch == '<' ||
                    ch == '>' || ch == '\'' || ch == '"' || ch == '\\' ||
                    ch == '*' || ch == '?' || ch == '[' || ch == ']' ||
                    ch == '~' || ch == '!' || ch == '%' || ch == '^' ||
                    ch == '#' || ch == '{' || ch == '}')
                    return NULL;
            }
            param_str += before;
            param_str += *opt;
            param_str += after;
        }
        // Finally replace template with collected or default options
        cmd = str_replace_n (cmd, replaced, how_many, *p->options? (char*)param_str.c_str() : p->defaultopt);
    }

    return cmd;
}


// Функция распаковки
int EXTERNAL_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
    char *cmd = prepare_cmd (this, unpackcmd);
    if (!cmd)  return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    int result = external_program (FALSE, callback, auxdata, packedfile, datafile, cmd, name, 0, header, &addtime);
    if (cmd != unpackcmd)  delete[] cmd;
    return result;
}

#ifndef FREEARC_DECOMPRESS_ONLY

// Функция упаковки
int EXTERNAL_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
    char *cmd = prepare_cmd (this, packcmd);
    if (!cmd)  return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    int result = external_program (TRUE, callback, auxdata, datafile, packedfile, cmd, name, 0, header, &addtime);
    if (cmd != packcmd)  delete[] cmd;
    return result;
}

// Записать в buf[MAX_METHOD_STRLEN] строку, описывающую метод сжатия и его параметры (функция, обратная к parse_EXTERNAL)
void EXTERNAL_METHOD::ShowCompressionMethod (char *buf)
{
    if (strequ (name, "pmm")) {
        char MemStr[100];
        showMem (cmem, MemStr);
        sprintf (buf, "pmm:%d:%s%s", order, MemStr, MRMethod==2? ":r2": (MRMethod==0? ":r0":""));
    } else {
        strncopy (buf, name, MAX_METHOD_STRLEN);
        size_t pos = strlen(buf);
        for (char** opt=options; *opt; opt++)
        {
            size_t olen = strlen(*opt);
            if (pos + 1 + olen >= MAX_METHOD_STRLEN) break;
            buf[pos++] = ':';
            memcpy(buf + pos, *opt, olen);
            pos += olen;
            buf[pos] = '\0';
        }
    }
}

// Изменить потребность в памяти, заодно оттюнинговав order
void EXTERNAL_METHOD::SetCompressionMem (MemSize _mem)
{
    if (can_set_mem && _mem>0) {
        order  +=  int (trunc (log(double(_mem)/cmem) / log(2) * 4));
        cmem=dmem=_mem;
    }
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)


// Конструирует объект типа EXTERNAL_METHOD/PPMonstr с заданными параметрами упаковки
// или возвращает NULL, если это другой метод сжатия или допущена ошибка в параметрах
COMPRESSION_METHOD* parse_PPMONSTR (char** parameters)
{
  // Если название метода (нулевой параметр) - "pmm", то разберём остальные параметры
  if (strcmp (parameters[0], "pmm") == 0) {
    // Дефолтные значения параметров для метода сжатия PPMonstr
    EXTERNAL_METHOD *p = new EXTERNAL_METHOD;
    p->name           = "pmm";
    p->MinCompression = 100;
    p->can_set_mem    = TRUE;
    p->order          = 16;
    p->cmem           = 192*mb;
    p->dmem           = 192*mb;
    p->MRMethod       = 1;
    p->header         = 1;
    p->datafile       = "$$arcdatafile$$.tmp";
    p->packedfile     = "$$arcdatafile$$.pmm";

    int error = 0;  // Признак того, что при разборе параметров произошла ошибка

    // Переберём все параметры метода (или выйдем раньше при возникновении ошибки при разборе очередного параметра)
    while (*++parameters && !error)
    {
      char *param = *parameters;
      if (start_with (param, "mem")) {
        param+=2;  // Обработать "mem..." как "m..."
      }
      if (strlen(param)==1) switch (*param) {    // Однобуквенные параметры
        case 'r':  p->MRMethod = 1; continue;
      }
      else switch (*param) {                    // Параметры, содержащие значения
        case 'm':  p->cmem = p->dmem = parseMem (param+1, &error); continue;
        case 'o':  p->order          = parseInt (param+1, &error); continue;
        case 'r':  p->MRMethod       = parseInt (param+1, &error); continue;
      }
      // Сюда мы попадаем, если в параметре не указано его название
      // Если этот параметр удастся разобрать как целое число (т.е. в нём - только цифры),
      // то присвоим его значение полю order, иначе попробуем разобрать его как mem
      int n = parseInt (param, &error);
      if (!error) p->order = n;
      else        error=0, p->cmem = p->dmem = parseMem (param, &error);
    }
    if (error)  {delete p; return NULL;}  // Ошибка при парсинге параметров метода

    // Создаёт packcmd/unpackcmd для PPMonstr
    char cmd[100];
    sprintf (cmd, "ppmonstr e -o%d -m%d -r%d %s", p->order, p->cmem>>20, p->MRMethod, p->datafile);
    p->packcmd = strdup_msg(cmd);
    sprintf (cmd, "ppmonstr d %s", p->packedfile);
    p->unpackcmd = strdup_msg(cmd);
    p->owns_cmds = true;

    return p;
  } else {
    return NULL;   // Это не метод PPMONSTR
  }
}

static int PPMONSTR_x = AddCompressionMethod (parse_PPMONSTR);   // Зарегистрируем парсер метода PPMONSTR




// ПОДДЕРЖКА ПРОИЗВОЛЬНЫХ ВНЕШНИХ УПАКОВЩИКОВ **********************************************************************

// Конструирует объект типа EXTERNAL_METHOD с заданными параметрами упаковки
// или возвращает NULL, если это другой метод сжатия или допущена ошибка в параметрах
COMPRESSION_METHOD* parse_EXTERNAL (char** parameters, void *method_template)
{
  if (strequ (parameters[0], ((EXTERNAL_METHOD*)method_template)->name)) {
    // Если название метода (нулевой параметр) соответствует названию проверяемого EXTERNAL метода, то разберём остальные параметры
    EXTERNAL_METHOD *p = new EXTERNAL_METHOD (*(EXTERNAL_METHOD*)method_template);

    // Копируем параметры метода внутрь нашего объекта
    char **param = parameters+1, **opt = p->options, *place = p->option_strings;
    char *place_end = p->option_strings + MAX_METHOD_STRLEN;
    int max_opts = MAX_PARAMETERS - 1;
    while (*param && max_opts > 0)
    {
      size_t plen = strlen(*param);
      if (place + plen + 1 > place_end) { delete p; return NULL; }
      memcpy (place, *param++, plen + 1);
      *opt++ = place;
      place += plen + 1;
      max_opts--;
    }
    *opt++ = NULL;

    return p;
  } else {
    return NULL;   // Это не метод EXTERNAL
  }
}


// Добавить в таблицу методов сжатия описанный пользователем в arc.ini внешний упаковщик.
// params содержит описание упаковщика из arc.ini. Возвращает 1, если описание корректно.
// Пример описания:
//   [External compressor: ccm123, ccmx123, ccm125, ccmx125]
//   mem = 276
//   packcmd   = {compressor} c $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
//   unpackcmd = {compressor} d $$arcpackedfile$$.tmp $$arcdatafile$$.tmp
//   datafile   = $$arcdatafile$$.tmp
//   packedfile = $$arcpackedfile$$.tmp
//
int AddExternalCompressor (char *params)
{
    // Разобьём описание метода сжатия на отдельные строки, хранящие его заголовок и параметры
    char  local_method [MAX_EXTERNAL_COMPRESSOR_SECTION_LENGTH];
    strncopy (local_method, params, MAX_METHOD_STRLEN);
    char* parameters [MAX_PARAMETERS];
    split (local_method, '\n', parameters, MAX_PARAMETERS);

    // Проверим, что первая строка - заголовок секции [External compressor]
    if (last_char(parameters[0])=='\r')  last_char(parameters[0]) = '\0';
    if (! (start_with (parameters[0], "[External compressor:")
           && end_with (parameters[0], "]")))
      return 0;

    // Извлечём из заголовка секции имена версий программы
    char *versions_list = strdup_msg (strchr(parameters[0],':')+1);
    std::vector<char *> local_strs;
    local_strs.push_back(versions_list);
    last_char(versions_list) = '\0';
    char* version_name [MAX_COMPRESSION_METHODS];
    int versions_count = split (versions_list, ',', version_name, MAX_COMPRESSION_METHODS);

    // Для каждой версии создаём отдельный объект EXTERNAL_METHOD
    EXTERNAL_METHOD *version  =  new EXTERNAL_METHOD[versions_count];
    auto cleanup_ext_local = [&]() {
      for (size_t li = 0; li < local_strs.size(); li++) free(local_strs[li]);
      delete[] version;
    };
    for (int i=0; i<versions_count; i++) {
        // Инициализируем шаблон EXTERNAL_METHOD именем очередной версии и параметрами по умолчанию
        version[i].name           = trim_spaces(version_name[i]);
        version[i].MinCompression = 100;
        version[i].can_set_mem    = FALSE;
        version[i].cmem           = 0;
        version[i].dmem           = 0;
        version[i].datafile       = "$$arcdatafile$$.tmp";
        version[i].packedfile     = "$$arcpackedfile$$.tmp";
        version[i].packcmd        = "";
        version[i].unpackcmd      = "";
        version[i].defaultopt     = "";
        version[i].solid          = 1;
        version[i].header         = 1;
    }


    // Теперь заполним эти шаблоны по описанию упаковщика, предоставленному пользователем
    // (команды упаковки/распаковки, требования к памяти и так далее).
    for (char **param=parameters;  *++param; ) {
        // Обработаем строку описания, разбив её на левую часть до '='
        // c названием параметра и правую часть с его значением
        char *s = *param;
        if (last_char(s)=='\r')  last_char(s) = '\0';  // На случай обработки файла с '\r\n' разделителями
        if (*s=='\0' || *s==';')  continue;  // Пропустим целиком пустую строку / строку комментариев
        while (*s && isspace((unsigned char)*s))  s++;   // Пропустим начальные пробелы в строке
        char *left = s;                   // Заякорим начало левой части (имени) параметра
        while (*s && !isspace((unsigned char)*s) && *s!='=')  s++;   // Найдём конец имени
        if (*s=='\0')  { cleanup_ext_local(); return 0; }
        if (*s!='=') {                         // Пропустим пробелы после имени, если нужно
            *s++ = '\0';
            while (*s && isspace((unsigned char)*s))  s++;
            if (*s!='=')  { cleanup_ext_local(); return 0; }
        }
        *s++ = '\0';                           // Поставим '\0' после имени
        while (*s && isspace((unsigned char)*s))  s++;        // Пропустим пробелы в начале правой части (значении)
        if (*s=='\0')  { cleanup_ext_local(); return 0; }
        char *right = s;                       // Заякорим начало значения

        // Теперь left содержит левую часть строки (до '=') без пробелов,
        // а right - правую часть без начальных пробелов.
        // Переберём все версии компрессора и обновим в них соответствующее поле
        for (int i=0; i<versions_count; i++) {
            int error = 0;  // Признак того, что при разборе параметров произошла ошибка
                 if (strequ (left, "mem"))         version[i].cmem = version[i].dmem = parseInt (right,&error)*mb;
            else if (strequ (left, "cmem"))        version[i].cmem        = parseInt (right,&error)*mb;
            else if (strequ (left, "dmem"))        version[i].dmem        = parseInt (right,&error)*mb;
            else if (strequ (left, "packcmd"))     { char *st = subst (strdup_msg(right), "{compressor}", version[i].name); local_strs.push_back(st); version[i].packcmd = st; }
            else if (strequ (left, "unpackcmd"))   { char *st = subst (strdup_msg(right), "{compressor}", version[i].name); local_strs.push_back(st); version[i].unpackcmd = st; }
            else if (strequ (left, "datafile"))    { char *st = subst (strdup_msg(right), "{compressor}", version[i].name); local_strs.push_back(st); version[i].datafile = st; }
            else if (strequ (left, "packedfile"))  { char *st = subst (strdup_msg(right), "{compressor}", version[i].name); local_strs.push_back(st); version[i].packedfile = st; }
            else if (strequ (left, "default"))     { char *st = subst (strdup_msg(right), "{compressor}", version[i].name); local_strs.push_back(st); version[i].defaultopt = st; }
            else if (strequ (left, "solid"))       version[i].solid       = parseInt (right, &error);
            else if (strequ (left, "header"))      version[i].header      = parseInt (right, &error);
            else                                   error=1;

            if (error)  { cleanup_ext_local(); return 0; }
        }
    }


    // Наконец, зарегистрируем парсер EXTERNAL метода сжатия, использующий эти шаблоны
    // для распознавания новых методов сжатия и получения всех необходимых сведений
    // о том, какие команды нужно вызывать для его реализации, через какие файлы
    // передавать данные и т.д.
    g_ext_alloc_batches.push_back(version);
    for (size_t li = 0; li < local_strs.size(); li++) g_ext_alloc_strs.push_back(local_strs[li]);
    for (int i=0; i<versions_count; i++) {
        AddExternalCompressionMethod (parse_EXTERNAL, &version[i]);
    }
    return 1;
}

// Псевдо-метод сжатия, записывающий все получаемые им данные в файл, и затем считывающий его.
// Автоматически вставляется между жрущими много памяти алгоритмами, например REP и LZMA
static int TEMPFILE_x = AddExternalCompressor ("[External compressor:tempfile]");   // Зарегистрируем парсер метода TEMPFILE


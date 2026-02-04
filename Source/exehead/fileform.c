/*
 * fileform.c
 * 
 * This file is a part of NSIS.
 * 
 * Copyright (C) 1999-2016 Nullsoft and Contributors
 * 
 * Licensed under the zlib/libpng license (the "License");
 * you may not use this file except in compliance with the License.
 * 
 * Licence details can be found in the file COPYING.
 * 
 * This software is provided 'as-is', without any express or implied
 * warranty.
 *
 * Unicode support by Jim Park -- 08/13/2007
 */

#include "../Platform.h"
#include "fileform.h"
#include "util.h"
#include "state.h"
#include "resource.h"
#include "lang.h"
#include "ui.h"
#include "exec.h"
#include "../crc32.h"
#include "../tchar.h"

#ifdef NSIS_CONFIG_COMPRESSION_SUPPORT
#ifdef NSIS_COMPRESS_USE_ZLIB
#include "../zlib/ZLIB.H"
#endif

#ifdef NSIS_COMPRESS_USE_LZMA
#include "../7zip/LZMADecode.h"
#define z_stream lzma_stream
#define inflateInit(x) lzmaInit(x)
#define inflateReset(x) lzmaInit(x)
#define inflate(x) lzmaDecode(x)
#define Z_OK LZMA_OK
#define Z_STREAM_END LZMA_STREAM_END
#endif

#ifdef NSIS_COMPRESS_USE_BZIP2
#include "../bzip2/bzlib.h"

#define z_stream DState
#define inflateInit(x) BZ2_bzDecompressInit(x)
#define inflateReset(x) BZ2_bzDecompressInit(x)

#define inflate(x) BZ2_bzDecompress(x)
#define Z_OK BZ_OK
#define Z_STREAM_END BZ_STREAM_END
#endif//NSIS_COMPRESS_USE_BZIP2
#endif//NSIS_CONFIG_COMPRESSION_SUPPORT

struct block_header g_blocks[BLOCKS_NUM];
header *g_header;
int g_flags;
int g_filehdrsize;
int g_is_uninstaller;
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
int g_has_external_file;
int _fltused = 0;
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT

HANDLE g_db_hFile=INVALID_HANDLE_VALUE;
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
HANDLE g_dbex_hFile=INVALID_HANDLE_VALUE;
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT

#if defined(NSIS_CONFIG_COMPRESSION_SUPPORT) && defined(NSIS_COMPRESS_WHOLE)
HANDLE dbd_hFile=INVALID_HANDLE_VALUE;
static DWORD dbd_size, dbd_pos, dbd_srcpos, dbd_fulllen;
#endif//NSIS_COMPRESS_WHOLE

static DWORD m_length;
static DWORD m_pos;

static int NSISCALL calc_percent()
{
  return MulDiv(min(m_pos>>1,m_length>>1),100,m_length>>1); // chop lowest bit off becuase of unsigned to signed
}

#ifdef NSIS_CONFIG_VISIBLE_SUPPORT
#if defined(NSIS_CONFIG_CRC_SUPPORT) || defined(NSIS_COMPRESS_WHOLE)
INT_PTR CALLBACK verProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
  if (uMsg == WM_INITDIALOG)
  {
    SetTimer(hwndDlg,1,250,NULL);
    uMsg = WM_TIMER;
  }
  if (uMsg == WM_TIMER)
  {
    TCHAR bt[64];
    int percent=calc_percent();
#ifdef NSIS_COMPRESS_WHOLE
    TCHAR *msg=g_header?_LANG_UNPACKING:_LANG_VERIFYINGINST;
#else
    TCHAR *msg=_LANG_VERIFYINGINST;
#endif
    wsprintf(bt,msg,percent);
    my_SetWindowText(hwndDlg,bt);
    my_SetDialogItemText(hwndDlg,IDC_STR,bt);
  }
  return FALSE;
}

DWORD verify_time;

void handle_ver_dlg(BOOL kill)
{
  static HWND hwnd;

  if (kill)
  {
    if (hwnd) DestroyWindow(hwnd);
    hwnd = NULL;

    return;
  }

  if (hwnd)
  {
    MessageLoop(0);
  }
  else if (GetTickCount() > verify_time)
  {
#ifdef NSIS_COMPRESS_WHOLE
    if (g_hwnd)
    {
      if (g_exec_flags.status_update & 1)
      {
        TCHAR bt[64];
        wsprintf(bt, _T("... %d%%"), calc_percent());
        update_status_text(0, bt);
      }
    }
    else
#endif
    {
      hwnd = CreateDialog(
        g_hInstance,
        MAKEINTRESOURCE(IDD_VERIFY),
        0,
        verProc
      );
      ShowWindow(hwnd, SW_SHOW);
    }
  }
}

#endif//NSIS_CONFIG_CRC_SUPPORT || NSIS_COMPRESS_WHOLE
#endif//NSIS_CONFIG_VISIBLE_SUPPORT

#ifdef NSIS_CONFIG_COMPRESSION_SUPPORT
static z_stream g_inflate_stream;
#endif

const TCHAR * NSISCALL loadHeaders(int cl_flags)
{
  DWORD length_of_all_following_data, left;
#ifdef NSIS_CONFIG_CRC_SUPPORT
  crc32_t crc = 0;
  int do_crc = 0;
#endif//NSIS_CONFIG_CRC_SUPPORT

  void *data;
  firstheader h;
  header *header;

  HANDLE db_hFile;

#ifdef C_ASSERT
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
{C_ASSERT(sizeof(firstheader) == sizeof(int) * 9);}
#else
{C_ASSERT(sizeof(firstheader) == sizeof(int) * 7);}
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
{C_ASSERT(sizeof(struct block_header) == sizeof(UINT_PTR) + sizeof(int));}
#endif

#ifdef NSIS_CONFIG_CRC_SUPPORT
#ifdef NSIS_CONFIG_VISIBLE_SUPPORT
  verify_time = GetTickCount() + 1000;
#endif
#endif//NSIS_CONFIG_CRC_SUPPORT

#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  g_has_external_file = 0;
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT

  GetModuleFileName(NULL, state_exe_path, NSIS_MAX_STRLEN);

  g_db_hFile = db_hFile = myOpenFile(state_exe_path, GENERIC_READ, OPEN_EXISTING);
  if (db_hFile == INVALID_HANDLE_VALUE)
  {
    return _LANG_CANTOPENSELF;
  }

  mystrcpy(state_exe_directory, state_exe_path);
  mystrcpy(state_exe_file, trimslashtoend(state_exe_directory));

  {
    LARGE_INTEGER size;
    if (!GetFileSizeEx(db_hFile, &size)) return _LANG_INVALIDCRC;
    left = m_length = (DWORD)(size.QuadPart & 0xffffffff);
  }
  while (left > 0)
  {
    static char temp[32768];
    DWORD l = min(left, (DWORD)(g_filehdrsize ? 32768 : 512));
    if (!ReadSelfFile(temp, l))
    {
#if defined(NSIS_CONFIG_CRC_SUPPORT) && defined(NSIS_CONFIG_VISIBLE_SUPPORT)
      handle_ver_dlg(TRUE);
#endif//NSIS_CONFIG_CRC_SUPPORT
      return _LANG_INVALIDCRC;
    }

    if (!g_filehdrsize)
    {
      mini_memcpy(&h, temp, sizeof(firstheader));
      if (
           (h.flags & (~FH_FLAGS_MASK)) == 0 &&
           h.siginfo == FH_SIG &&
           h.nsinst[2] == FH_INT3 &&
           h.nsinst[1] == FH_INT2 &&
           h.nsinst[0] == FH_INT1
         )
      {
        g_filehdrsize = m_pos;

#if defined(NSIS_CONFIG_CRC_SUPPORT) || defined(NSIS_CONFIG_SILENT_SUPPORT)
        cl_flags |= h.flags;
#endif

#ifdef NSIS_CONFIG_SILENT_SUPPORT
        g_exec_flags.silent |= cl_flags & FH_FLAGS_SILENT;
#endif

        length_of_all_following_data = (DWORD)h.length_of_all_following_data;
        if (length_of_all_following_data > left)
          return _LANG_INVALIDCRC;

#ifdef NSIS_CONFIG_CRC_SUPPORT
        if ((cl_flags & FH_FLAGS_FORCE_CRC) == 0)
        {
          if (cl_flags & FH_FLAGS_NO_CRC)
            break;
        }

        do_crc++;

#ifndef NSIS_CONFIG_CRC_ANAL
        left = length_of_all_following_data - 4;
        // end crc checking at crc :) this means you can tack stuff on the end and it'll still work.
#else //!NSIS_CONFIG_CRC_ANAL
        left -= 4;
#endif//NSIS_CONFIG_CRC_ANAL
        // this is in case the end part is < 512 bytes.
        if (l > left) l = left;

#else//!NSIS_CONFIG_CRC_SUPPORT
        // no crc support, no need to keep on reading
        break;
#endif//!NSIS_CONFIG_CRC_SUPPORT
      }
    }
#ifdef NSIS_CONFIG_CRC_SUPPORT

#ifdef NSIS_CONFIG_VISIBLE_SUPPORT

#ifdef NSIS_CONFIG_SILENT_SUPPORT
    else if ((cl_flags & FH_FLAGS_SILENT) == 0)
#endif//NSIS_CONFIG_SILENT_SUPPORT
    {
      handle_ver_dlg(FALSE);
    }
#endif//NSIS_CONFIG_VISIBLE_SUPPORT

#ifndef NSIS_CONFIG_CRC_ANAL
    if (left < m_length)
#endif//NSIS_CONFIG_CRC_ANAL
      crc = CRC32(crc, (unsigned char*)temp, l);

#endif//NSIS_CONFIG_CRC_SUPPORT
    m_pos += l;
    left -= l;
  }

#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  if (h.datablock_highpart & 0x80000000 && !(h.flags & FH_FLAGS_UNINSTALL))
  {
    TCHAR path_ext[MAX_PATH];
    // remove flag from length
    h.datablock_highpart &= 0x7fffffff;
    g_has_external_file++;

    mystrcpy(path_ext, state_exe_path);
    mystrcpy(path_ext, trimextension(path_ext));

    wsprintf(path_ext, _T("%s.nsisbin"), path_ext);
    g_dbex_hFile = myOpenFile(path_ext, GENERIC_READ, OPEN_EXISTING);
    if (g_dbex_hFile == INVALID_HANDLE_VALUE)
      return _LANG_INVALIDCRC;
  }
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT

#ifdef NSIS_CONFIG_VISIBLE_SUPPORT
#ifdef NSIS_CONFIG_CRC_SUPPORT
  handle_ver_dlg(TRUE);
#endif//NSIS_CONFIG_CRC_SUPPORT
#endif//NSIS_CONFIG_VISIBLE_SUPPORT
  if (!g_filehdrsize)
    return _LANG_INVALIDCRC;

#ifdef NSIS_CONFIG_CRC_SUPPORT
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  if (do_crc || g_has_external_file)
#else //!NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  if (do_crc)
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  {
    crc32_t fcrc;
    SetSelfFilePointer(m_pos);
    if (!ReadSelfFile(&fcrc, sizeof(crc32_t)) || crc != fcrc)
      return _LANG_INVALIDCRC;
  }
#endif//NSIS_CONFIG_CRC_SUPPORT

  data = (void *)GlobalAlloc(GPTR,h.length_of_header);

#ifdef NSIS_COMPRESS_WHOLE
  inflateReset(&g_inflate_stream);

  {
    TCHAR fno[MAX_PATH];
    my_GetTempFileName(fno, state_temp_dir);
    dbd_hFile=CreateFile(fno,GENERIC_WRITE|GENERIC_READ,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,NULL);
    if (dbd_hFile == INVALID_HANDLE_VALUE)
      return _LANG_ERRORWRITINGTEMP;
  }
  dbd_srcpos = SetSelfFilePointer(g_filehdrsize + sizeof(firstheader));
#ifdef NSIS_CONFIG_CRC_SUPPORT
  dbd_fulllen = dbd_srcpos - sizeof(h) + length_of_all_following_data - ((h.flags & FH_FLAGS_NO_CRC) ? 0 : sizeof(crc32_t));
#else
  dbd_fulllen = dbd_srcpos - sizeof(h) + length_of_all_following_data;
#endif//NSIS_CONFIG_CRC_SUPPORT
#else
  SetSelfFilePointer(g_filehdrsize + sizeof(firstheader));
#endif//NSIS_COMPRESS_WHOLE

  if (GetCompressedDataFromExeheadToMemory(data, h.length_of_header) != h.length_of_header)
    return _LANG_INVALIDCRC;

  header = g_header = data;
  g_flags = header->flags;

#ifdef NSIS_CONFIG_UNINSTALL_SUPPORT
  if (h.flags & FH_FLAGS_UNINSTALL)
    g_is_uninstaller++;
#endif

  // set offsets to real memory offsets rather than installer's header offset
  left = BLOCKS_NUM;
  while (left--)
  {
#ifdef DEBUG
    if ((UINT_PTR) h.length_of_header < header->blocks[left].offset)
      return _LANG_GENERIC_ERROR; // Should never happen
#endif
    header->blocks[left].offset += (UINT_PTR) data;
  }

#ifdef NSIS_COMPRESS_WHOLE
  header->blocks[NB_DATA].offset = dbd_pos;
#else
  {
    LARGE_INTEGER pos;
    pos.QuadPart = 0;
    SetFilePointerEx(db_hFile,pos,&pos,FILE_CURRENT);
    header->blocks[NB_DATA].offset = (UINT_PTR)pos.QuadPart;
  }
#endif

  mini_memcpy(&g_blocks, &header->blocks, sizeof(g_blocks));

  return 0;
}

#define IBUFSIZE 16384
#define OBUFSIZE 32768

// returns -3 if compression error/eof/etc

#if !defined(NSIS_COMPRESS_WHOLE) || !defined(NSIS_CONFIG_COMPRESSION_SUPPORT)

int myReadFileData(LPVOID buffer, const int len, const int exehead_only)
{
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  if (g_has_external_file && !exehead_only)
  {
    if (!ReadExternalFile(buffer, len)) return 0;
  }
  else
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  {
    if (!ReadSelfFile(buffer, len)) return 0;
  }
  return 1;
}

INT64 myGetFilePointer(void)
{
  LARGE_INTEGER liDistanceToMove, ret_pos;
  liDistanceToMove.QuadPart = 0;
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  if (g_has_external_file)
  {
    SetFilePointerEx(g_dbex_hFile,liDistanceToMove,&ret_pos,FILE_CURRENT);
  }
  else
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  {
    SetFilePointerEx(g_db_hFile,liDistanceToMove,&ret_pos,FILE_CURRENT);
    ret_pos.QuadPart -= g_blocks[NB_DATA].offset;
  }
  return ret_pos.QuadPart;
}

void mySetFilePointer(INT64 offset)
{
  if (offset >= 0)
  {
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
    if (g_has_external_file)
    {
      SetExternalFilePointer(offset);
    }
    else
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
    {
      SetSelfFilePointer((DWORD)(g_blocks[NB_DATA].offset+offset));
    }
  }
}

#ifdef NSIS_CONFIG_CRC_SUPPORT
crc32_t myCRCdata(const int len)
{
  static char inbuf[IBUFSIZE];
  TCHAR progress[64];
  int left = len & 0x7fffffff, total_len = left, compressed = len & 0x80000000;
  DWORD ltc = GetTickCount(), tc;
  crc32_t crc = 0;

  if (left < 0) return 0;
  while (left > 0)
  {
    int l = min(IBUFSIZE, left);
    if (!myReadFileData((LPVOID)inbuf, l, 0)) return 0;
    crc = CRC32(crc, inbuf, l);
    tc=GetTickCount();
    if (g_exec_flags.status_update & 1 && (tc - ltc > 200 || !compressed) && compressed)
    {
      wsprintf(progress, _T("... (CRC) %d%%"), MulDiv(total_len - left, 100, total_len));
      update_status_text(0, progress);
      ltc=tc;
    }
    left -= l;
  }
  return crc;
}
#endif //NSIS_CONFIG_CRC_SUPPORT

// Decompress data.
int NSISCALL _dodecomp(INT64 offset, HANDLE hFileOut, unsigned char *outbuf, int outbuflen, crc32_t ex_crc)
{
  static char inbuffer[IBUFSIZE+OBUFSIZE];
  char *outbuffer;
  int outbuffer_len=outbuf?outbuflen:OBUFSIZE;
  int retval=0;
  int input_len;
  int exehead_only = offset == EXEHEAD_ONLY_READ;

  outbuffer = outbuf?(char*)outbuf:(inbuffer+IBUFSIZE);

  // EXEHEAD_ONLY_READ indicates an exehead only read, which is required for split
  // installers as the function doesn't know if it's from the exehead or the datablock.
  // The define is GetCompressedDataFromExeheadToMemory(*outbuf, outbuflen).
  mySetFilePointer(offset);
  if (!myReadFileData((LPVOID)&input_len, sizeof(int), exehead_only)) return -3;

#ifdef NSIS_CONFIG_CRC_SUPPORT
#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
  if (offset >= -1 && g_has_external_file)
  {
    INT64 pos = offset < 0 ? myGetFilePointer() : offset + sizeof(int);
    crc32_t ret_crc = myCRCdata(input_len); // needs the compressed bit for notify text display
    mySetFilePointer(pos);
    if (ret_crc != ex_crc) return -3;
  }
#endif //NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
#endif //NSIS_CONFIG_CRC_SUPPORT

#ifdef NSIS_CONFIG_COMPRESSION_SUPPORT
  if (input_len & 0x80000000) // compressed
  {
    TCHAR progress[64];
    int input_len_total;
    DWORD ltc = GetTickCount(), tc;

    inflateReset(&g_inflate_stream);
    input_len_total = input_len &= 0x7fffffff; // take off top bit.

    while (input_len > 0)
    {
      int l=min(input_len,IBUFSIZE);
      int err;

      if (!myReadFileData((LPVOID)inbuffer,l,exehead_only)) return -3;

      g_inflate_stream.next_in = (unsigned char*) inbuffer;
      g_inflate_stream.avail_in = l;
      input_len-=l;

      for (;;)
      {
        int u;

        g_inflate_stream.next_out = (unsigned char*) outbuffer;
        g_inflate_stream.avail_out = (unsigned int)outbuffer_len;

        err=inflate(&g_inflate_stream);

        if (err<0) return -4;

        u=BUGBUG64TRUNCATE(int, (size_t)((char*)g_inflate_stream.next_out - outbuffer));

        tc=GetTickCount();
        if (g_exec_flags.status_update & 1 && (tc - ltc > 200 || !input_len))
        {
          wsprintf(progress, _T("... %d%%"), MulDiv(input_len_total - input_len, 100, input_len_total));
          update_status_text(0, progress);
          ltc=tc;
        }

        // if there's no output, more input is needed
        if (!u)
          break;

        if (!outbuf)
        {
          if (!myWriteFile(hFileOut,outbuffer,u)) return -2;
          retval+=u;
        }
        else
        {
          retval+=u;
          outbuffer_len-=u;
          outbuffer=(char*)g_inflate_stream.next_out;
        }
        if (err==Z_STREAM_END) return retval;
      }
    }
  }
  else
#endif//NSIS_CONFIG_COMPRESSION_SUPPORT
  {
    if (!outbuf)
    {
      while (input_len > 0)
      {
        DWORD l=min(input_len,outbuffer_len);

        if (!myReadFileData((LPVOID)inbuffer,l,exehead_only)) return -3;
        if (!myWriteFile(hFileOut,inbuffer,l)) return -2;
        retval+=l;
        input_len-=l;
      }
    }
    else
    {
      int l=min(input_len,outbuflen);
      if (!myReadFileData((LPVOID)outbuf,l,exehead_only)) return -3;
      retval=l;
    }
  }
  return retval;
}
#else//NSIS_COMPRESS_WHOLE

static char _inbuffer[IBUFSIZE];
static char _outbuffer[OBUFSIZE];
extern DWORD m_length;
extern DWORD m_pos;
extern INT_PTR CALLBACK verProc(HWND, UINT, WPARAM, LPARAM);
extern INT_PTR CALLBACK DialogProc(HWND, UINT, WPARAM, LPARAM);
static int NSISCALL __ensuredata(int amount)
{
  int needed=(int)amount-(dbd_size-dbd_pos);
#ifdef NSIS_CONFIG_VISIBLE_SUPPORT
  verify_time=GetTickCount()+500;
#endif
  if (needed>0)
  {
    SetSelfFilePointer(dbd_srcpos);
    {
      LARGE_INTEGER liDistanceToMove;
      liDistanceToMove.QuadPart = dbd_size;
      if (!SetFilePointerEx(dbd_hFile,liDistanceToMove,NULL,FILE_BEGIN)) return -1;
    }
    m_length=(DWORD)needed;
    m_pos=0;
    for (;;)
    {
      int err;
      DWORD l=min(IBUFSIZE,dbd_fulllen-dbd_srcpos);
      if (!ReadSelfFile((LPVOID)_inbuffer,l)) return -1;
      dbd_srcpos+=l;
      g_inflate_stream.next_in=(unsigned char*)_inbuffer;
      g_inflate_stream.avail_in=l;
      do
      {
        DWORD r;
#ifdef NSIS_CONFIG_VISIBLE_SUPPORT
        if (g_header)
#ifdef NSIS_CONFIG_SILENT_SUPPORT
          if (!g_exec_flags.silent)
#endif
          {
            m_pos=m_length-((int)amount-(dbd_size-dbd_pos));

            handle_ver_dlg(FALSE);
          }
#endif//NSIS_CONFIG_VISIBLE_SUPPORT
        g_inflate_stream.next_out=(unsigned char*)_outbuffer;
        g_inflate_stream.avail_out=OBUFSIZE;
        err=inflate(&g_inflate_stream);
        if (err<0)
        {
          return -3;
        }
        r=BUGBUG64TRUNCATE(DWORD,(UINT_PTR)g_inflate_stream.next_out)-BUGBUG64TRUNCATE(DWORD,(UINT_PTR)_outbuffer);
        if (r)
        {
          if (!myWriteFile(dbd_hFile,_outbuffer,r))
          {
            return -2;
          }
          dbd_size+=r;
        }
        else if (g_inflate_stream.avail_in || !l) return -3;
        else break;
      }
      while (g_inflate_stream.avail_in);
      if ((int)amount-(dbd_size-dbd_pos) <= 0) break;
    }
    {
      LARGE_INTEGER liDistanceToMove;
      liDistanceToMove.QuadPart = dbd_pos;
      if (!SetFilePointerEx(dbd_hFile,liDistanceToMove,NULL,FILE_BEGIN)) return -1;
    }
  }
#ifdef NSIS_CONFIG_VISIBLE_SUPPORT
  handle_ver_dlg(TRUE);
#endif//NSIS_CONFIG_VISIBLE_SUPPORT
  return 0;
}


int NSISCALL _dodecomp(INT64 offset, HANDLE hFileOut, unsigned char *outbuf, int outbuflen, crc32_t ex_crc)
{
  DWORD r;
  int input_len;
  int retval;
  if (offset>=0)
  {
    dbd_pos=(DWORD)(g_blocks[NB_DATA].offset+offset);
    {
      LARGE_INTEGER liDistanceToMove;
      liDistanceToMove.QuadPart = dbd_pos;
      if (!SetFilePointerEx(dbd_hFile,liDistanceToMove,NULL,FILE_BEGIN)) return -1;
    }
  }
  retval=__ensuredata(sizeof(int));
  if (retval<0) return retval;

  if (!myReadFile(dbd_hFile,(LPVOID)&input_len,sizeof(int))) return -3;
  dbd_pos+=sizeof(int);

  retval=__ensuredata(input_len);
  if (retval < 0) return retval;

  if (!outbuf)
  {
    while (input_len > 0)
    {
      DWORD l=min(input_len,IBUFSIZE);
      if (!myReadFile(dbd_hFile,(LPVOID)_inbuffer,r=l)) return -3;
      if (!myWriteFile(hFileOut,_inbuffer,r)) return -2;
      retval+=r;
      input_len-=r;
      dbd_pos+=r;
    }
  }
  else
  {
    if (!ReadFile(dbd_hFile,(LPVOID)outbuf,min(input_len,outbuflen),&r,NULL)) return -3;
    retval=r;
    dbd_pos+=r;
  }
  return retval;
}
#endif//NSIS_COMPRESS_WHOLE

BOOL NSISCALL ReadSelfFile(LPVOID lpBuffer, DWORD nNumberOfBytesToRead)
{
  return myReadFile(g_db_hFile,lpBuffer,nNumberOfBytesToRead);
}

DWORD NSISCALL SetSelfFilePointer(DWORD lDistanceToMove)
{
  LARGE_INTEGER liDistanceToMove;
  liDistanceToMove.QuadPart = lDistanceToMove;
  return !SetFilePointerEx(g_db_hFile,liDistanceToMove,&liDistanceToMove,FILE_BEGIN) ? INVALID_SET_FILE_POINTER : (DWORD)(liDistanceToMove.QuadPart & 0xffffffff);
}

#ifdef NSIS_CONFIG_EXTERNAL_FILE_SUPPORT
BOOL NSISCALL ReadExternalFile(LPVOID lpBuffer, DWORD nNumberOfBytesToRead)
{
  return myReadFile(g_dbex_hFile,lpBuffer,nNumberOfBytesToRead);
}

INT64 NSISCALL SetExternalFilePointer(INT64 lDistanceToMove)
{
  LARGE_INTEGER liDistanceToMove;
  liDistanceToMove.QuadPart = lDistanceToMove;
  return !SetFilePointerEx(g_dbex_hFile,liDistanceToMove,&liDistanceToMove,FILE_BEGIN) ? INVALID_SET_FILE_POINTER : liDistanceToMove.QuadPart;
}
#endif

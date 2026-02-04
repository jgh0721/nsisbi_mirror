/*
 * mtwdecompress.c
 *
 * This file is a part of the multithread wrapper for NSIS.
 *
 * Copyright (C) 2021-2023 Jason Ross (JasonFriday13)
 *
 * Licensed under the zlib/libpng license (the "License");
 * you may not use this file except in compliance with the License.
 *
 * Licence details can be found in the file COPYING.
 *
 * This software is provided 'as-is', without any express or implied
 * warranty.
 */

#include "../Platform.h"
#include "mtwcommon.h"
#include "mtwthreads.h"
#include "mtwjob.h"
#include "mtwdecompress.h"

enum {
  MTWD_START = 0,
  MTWD_GETLENGTHFIRST,
  MTWD_GETLENGTHSECOND,
  MTWD_GETLENGTHTHIRD,
  MTWD_COPYIN,
  MTWD_COPYINFULL,
  MTWD_COPYINPARTIAL,
  MTWD_DECOMPRESSBLOCK,
  MTWD_PROCESSSTATE,
  MTWD_HAVEDECOMPRESSED,
  MTWD_HAVEOUT,
  MTWD_STREAMEND,
} MTWD_STAGE;

#ifdef NSIS_COMPRESS_USE_ZLIB
#include "../zlib/ZLIB.H"
#define inflateEnd(x)
#endif

#ifdef NSIS_COMPRESS_USE_BZIP2
#include "../bzip2/bzlib.h"

#define z_stream DState
#define inflateInit(x) BZ2_bzDecompressInit(x)
#define inflateReset(x) BZ2_bzDecompressInit(x)

#define inflate(x) BZ2_bzDecompress(x)
#define inflateEnd(x)
#define Z_OK BZ_OK
#define Z_STREAM_END BZ_STREAM_END
#endif//NSIS_COMPRESS_USE_BZIP2

#ifdef NSIS_COMPRESS_USE_LZMA
#include "../7zip/LZMADecode.h"
#define z_stream lzma_stream
#define inflateInit(x) lzmaInit(x)
#define inflateReset(x) lzmaInit(x)
#define inflate(x) lzmaDecode(x)
#define inflateEnd(x) lzmaEnd(x)
#define Z_OK LZMA_OK
#define Z_STREAM_END LZMA_STREAM_END
#endif

#ifdef NSIS_COMPRESS_USE_LZ4
#include "../lz4/lz4decompress.h"
#define z_stream lz4_decstream
#define inflateInit(x) lz4Init(x)
#define inflateReset(x) lz4Init(x)
#define inflate(x) lz4Decode(x)
#define inflateEnd(x)
#define Z_OK LZ4_OK
#define Z_STREAM_END LZ4_STREAM_END
#endif

unsigned int decompress_thread(void *arg)
{
  PMTWJOB job = (PMTWJOB)arg;
  z_stream *inflate_stream = (z_stream*)job->optional;

  inflateReset(inflate_stream);
  inflate_stream->next_in = (unsigned char*)job->input;
  inflate_stream->avail_in = job->input_size;
  inflate_stream->next_out = (unsigned char*)job->output;
  inflate_stream->avail_out = MTW_BLOCK_DATA_SIZE;
  job->ret_value = inflate(inflate_stream);
  job->output_size = (unsigned int)((char*)inflate_stream->next_out - job->output);
  inflateEnd(inflate_stream);

  FinishJob(job);
  _FREE(inflate_stream);
  _FREE(job);
  return 0;
}

int add_threaded_job(mtw_decstream *s)
{
  void *inflate_stream = _ALLOC(sizeof(z_stream));
  PMTWJOB job;
  if (!inflate_stream) return 0;
  job = MakeJob(s->MTW_State.pInBuf, s->MTW_State.inCount, MTW_BLOCK_SIZE, s->MTW_State.d_in_seq_number, inflate_stream);
  if (!job) return 0;

  mt_add(s->MTW_State.d_ctx, (data_function)decompress_thread, (void*)job);
  return 1;
}

int dmtwInit(mtw_decstream *s, unsigned int num_threads)
{
  int i, error = 0;

  if (s->MTW_State.init) dmtwEnd(s);
  for (i = 0; i < sizeof(s->MTW_State); i++)
    *((char *)&s->MTW_State + i) = 0;

  s->MTW_State.d_in_seq_number = s->MTW_State.d_out_seq_number = 0;
  s->MTW_State.d_in_finish = 0;
  s->MTW_State.d_num_threads = num_threads;

  s->MTW_State.d_ctx = mt_create(num_threads);
  error |= !s->MTW_State.d_ctx;

  s->MTW_State.pInBuf = (char *)_ALLOC(MTW_BLOCK_BUF_SIZE);
  s->MTW_State.pDecBuf = (char *)_ALLOC(MTW_BLOCK_DATA_SIZE);
  error |= !s->MTW_State.pInBuf;
  error |= !s->MTW_State.pDecBuf;
  error |= !InitJobContext();

  s->MTW_State.init = !error;
  return s->MTW_State.init;
}

void dmtwEnd(mtw_decstream *s)
{
  if (!s->MTW_State.init) return;

  s->MTW_State.d_in_seq_number = s->MTW_State.d_out_seq_number = 0;
  FreeJobContext();
  if (s->MTW_State.d_ctx) mt_free(s->MTW_State.d_ctx), s->MTW_State.d_ctx = NULL;

  if (s->MTW_State.pDecBuf) _FREE(s->MTW_State.pDecBuf), s->MTW_State.pDecBuf = NULL;
  if (s->MTW_State.pInBuf) _FREE(s->MTW_State.pInBuf), s->MTW_State.pInBuf = NULL;
  s->MTW_State.init = 0;
}

int dmtwDecode(mtw_decstream *s)
{
  for (;;)
  {
    switch (s->MTW_State.stage)
    {
    case MTWD_START:
    case MTWD_GETLENGTHFIRST:
      if (s->avail_in < 1)
      {
        s->MTW_State.stage = MTWD_PROCESSSTATE;
        break;
      }
      s->MTW_State.blockLength = 0;
      s->MTW_State.blockLength = (unsigned char)*s->next_in++, --s->avail_in;
      s->MTW_State.stage = MTWD_GETLENGTHSECOND;
    case MTWD_GETLENGTHSECOND:
      if (s->avail_in < 1)
        return MTW_OK;
      s->MTW_State.blockLength |= (unsigned short)(*s->next_in++ << 8) & 0xFF00, --s->avail_in;
      s->MTW_State.stage = MTWD_GETLENGTHTHIRD;
    case MTWD_GETLENGTHTHIRD:
      if (s->avail_in < 1)
        return MTW_OK;
      s->MTW_State.blockLength |= (unsigned int)(*s->next_in++ << 16) & 0x00FF0000, --s->avail_in;
      s->MTW_State.stage = MTWD_COPYIN;
    case MTWD_COPYIN:
      if (s->MTW_State.blockLength == 0 && !s->avail_in)
      {
        s->MTW_State.stage = MTWD_PROCESSSTATE; // aka input stream end
        s->MTW_State.d_in_finish++;
        break;
      }
      s->MTW_State.stage = s->MTW_State.blockLength < s->avail_in ? MTWD_COPYINFULL : MTWD_COPYINPARTIAL;
      break;
    case MTWD_COPYINFULL:
      for (s->MTW_State.inCount = 0; s->MTW_State.inCount < s->MTW_State.blockLength; s->MTW_State.inCount++)
        *(s->MTW_State.pInBuf + s->MTW_State.inCount) = *s->next_in++, --s->avail_in;
      s->MTW_State.stage = MTWD_DECOMPRESSBLOCK;
      break;
    case MTWD_COPYINPARTIAL:
      {
        unsigned int i, avail = s->MTW_State.blockLength - s->MTW_State.inCount < s->avail_in ? s->MTW_State.blockLength - s->MTW_State.inCount : s->avail_in;
        for (i = 0; i < avail; i++)
          *(s->MTW_State.pInBuf + s->MTW_State.inCount + i) = *s->next_in++, --s->avail_in;
        s->MTW_State.inCount += i;
        if (s->MTW_State.inCount < s->MTW_State.blockLength) return MTW_OK;
        s->MTW_State.stage = MTWD_DECOMPRESSBLOCK;
        break;
      }
    case MTWD_DECOMPRESSBLOCK:
      {
        if (add_threaded_job(s))
        {
          s->MTW_State.inCount = 0;
          s->MTW_State.d_in_seq_number++;
          s->MTW_State.stage = MTWD_PROCESSSTATE;
          break;
        }
        else
        {
          s->MTW_State.stage = MTWD_STREAMEND;
          dmtwEnd(s);
          return MTW_NOT_ENOUGH_MEM;
        }
      }
    break;
    case MTWD_PROCESSSTATE:
      {
        // flush the output buffer first if we have one
        if (s->MTW_State.pDecSeeker)
        {
          if (s->MTW_State.pDecSeeker != s->MTW_State.pDecBufEnd)
          {
            if (s->avail_out)
            {
              s->MTW_State.stage = MTWD_HAVEOUT;
              break;
            }
            else
              return MTW_OK;
          }
          else
          {
            s->MTW_State.pDecSeeker = NULL;
            break;
          }
        }
        else // otherwise continue the processing loop
        {
          if (JobHaveNextOut(s->MTW_State.d_out_seq_number))
          {
            s->MTW_State.stage = MTWD_HAVEDECOMPRESSED;
            break;
          }
          // check for stream end
          if (s->MTW_State.d_in_finish && !JobCountNextOut() && s->MTW_State.d_in_seq_number == s->MTW_State.d_out_seq_number)
          {
            dmtwEnd(s);
            s->MTW_State.stage = MTWD_STREAMEND;
            break;
          }
          // add more data if we have room
          if (!s->MTW_State.d_in_finish && JobCountNextOut() < s->MTW_State.d_num_threads)
          {
            if (s->avail_in)
            {
              s->MTW_State.stage = MTWD_START;
              break;
            }
            else
              return MTW_OK;
          }
          // continue waiting
          break;
        }
      }
    break;
    case MTWD_HAVEDECOMPRESSED:
      {
        int ret;
        s->MTW_State.pDecBufEnd = JobGetNextOut(s->MTW_State.pDecBuf, s->MTW_State.d_out_seq_number, &ret);
        if (s->MTW_State.pDecBufEnd != NULL && ret >= 0)
        {
          s->MTW_State.pDecSeeker = s->MTW_State.pDecBuf;
          s->MTW_State.d_out_seq_number++;
          s->MTW_State.stage = MTWD_PROCESSSTATE;
          break;
        }
        else
        {
          s->MTW_State.stage = MTWD_STREAMEND;
          dmtwEnd(s);
          return MTW_DATA_ERROR;
        }
      }
    break;
    case MTWD_HAVEOUT:
      {
        size_t i, outbytes = s->avail_out > (unsigned int)(s->MTW_State.pDecBufEnd - s->MTW_State.pDecSeeker) ? (unsigned int)(s->MTW_State.pDecBufEnd - s->MTW_State.pDecSeeker) : s->avail_out;

        for (i = 0; i < outbytes; i++)
          *s->next_out++ = *s->MTW_State.pDecSeeker++, s->avail_out--;

        s->MTW_State.stage = MTWD_PROCESSSTATE;
      }
    break;
    case MTWD_STREAMEND:
      return MTW_STREAM_END;
    }
  }
  return MTW_OK;
}

#ifndef _CODEBOOK_H
#define _CODEBOOK_H

#include <fstream>
#include <sstream>
#include <string>
#include <stdint.h>
#include <cstdlib>
#include "errors.h"
#include "Bit_stream.h"

using namespace std;

/* stuff from Tremor (lowmem) */
namespace {
int ilog(unsigned int v){
  int ret=0;
  while(v){
    ret++;
    v>>=1;
  }
  return(ret);
}

unsigned int _book_maptype1_quantvals(unsigned int entries, unsigned int dimensions){
  if(entries==0 || dimensions==0) return 0;
  /* get us a starting hint, we'll polish it below */
  int bits=ilog(entries);
  int shift=(bits>0)?(int)((uint64_t)(bits-1)*(dimensions-1)/dimensions):0;
  unsigned int vals=(shift>=32)?0:(entries>>shift);

  for(unsigned int iter=0; iter<65536; iter++){
    uint64_t acc=1;
    uint64_t acc1=1;
    bool ovf=false, ovf1=false;
    for(unsigned int i=0;i<dimensions;i++){
      if(vals==0){ acc=0; }
      else if(acc>(uint64_t)entries/vals){ ovf=true; }
      else { acc*=vals; }
      if(acc1>(uint64_t)entries/(vals+1)){ ovf1=true; }
      else { acc1*=vals+1; }
    }
    if(!ovf && acc<=entries && (ovf1 || acc1>entries)){
      return vals;
    }else if(ovf || acc>entries){
      if(vals==0) return 0;
      vals--;
    }else{
      if(vals>=entries) return entries;
      vals++;
    }
  }
  return 0;
}

}

class codebook_library
{
    char * codebook_data;
    long * codebook_offsets;
    long codebook_count;

    // Intentionally undefined
    codebook_library& operator=(const codebook_library& rhs);
    codebook_library(const codebook_library& rhs);

public:
    codebook_library(const string& filename);
    codebook_library(const char* data, long size);
    codebook_library(void);

    ~codebook_library()
    {
        delete [] codebook_data;
        delete [] codebook_offsets;
    }

    const char * get_codebook(int i) const
    {
        if (!codebook_data || !codebook_offsets)
        {
            throw Parse_error_str("codebook library not loaded");
        }
        if (i >= codebook_count-1 || i < 0) return NULL;
        return &codebook_data[codebook_offsets[i]];
    }

    long get_codebook_size(int i) const
    {
        if (!codebook_data || !codebook_offsets)
        {
            throw Parse_error_str("codebook library not loaded");
        }
        if (i >= codebook_count-1 || i < 0) return -1;
        return codebook_offsets[i+1]-codebook_offsets[i];
    }

    void rebuild(int i, Bit_oggstream& bos);

    void rebuild(Bit_stream &bis, unsigned long cb_size, Bit_oggstream& bos);

    void copy(Bit_stream &bis, Bit_oggstream& bos);
};
#endif

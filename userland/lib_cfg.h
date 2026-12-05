#pragma once
#include <stdbool.h>
#include <stddef.h>

/*
 * SYNTAX:
 *  [Section]
 *  str="value"
 *  int=123
 *  bool=true
 *  float=123.0f
 *  
 *  # this is my second section
 *  [Section2]
 *  str="value"
 *  int=123
 *  bool=true
 *  float=123.0f
 *  #* 
 *  This is Multiline commend
 *  Hi!
 *  *#
 */

typedef struct {
    int fd;
    size_t position;
    size_t file_size;
    char* buffer;
    size_t buffer_size;
    bool is_open;
} config_file_t;

int OpenFile(const char* path, config_file_t* out);
int CloseFile(config_file_t* file);

int GetIntValue(const char* section, const char* key, config_file_t* file, int* out);
int GetFloatValue(const char* section, const char* key, config_file_t* file, float* out);
int GetStringValue(const char* section, const char* key, config_file_t* file, char* out, size_t out_size);
int GetBoolValue(const char* section, const char* key, config_file_t* file, bool* out);
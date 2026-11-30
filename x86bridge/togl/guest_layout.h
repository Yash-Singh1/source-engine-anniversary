#pragma once

// Layout shared by the i386 recorders and the native replay code.
#define TOGL_PROXY_BATCH 12
#define TOGL_BATCH_CURSOR 0
#define TOGL_BATCH_STACK_LOW 4
#define TOGL_BATCH_STACK_SIZE 8
#define TOGL_BATCH_DATA 12
#define TOGL_BATCH_SIZE 16384
#define TOGL_BATCH_MAX_CONSTANTS 256
#define TOGL_BATCH_MAX_RECORD (12 + 16 * TOGL_BATCH_MAX_CONSTANTS)

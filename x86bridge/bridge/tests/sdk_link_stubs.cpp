// Out-of-line SDK functions the adapters reach through inline header code. The engine links
// tier1 and provides them; the standalone link check gets these stubs.
#include "sdk_headers.h"

void bf_read::SetOverflowFlag() { m_bOverflow = true; }
const char *bf_write::GetDebugName() { return m_pDebugName; }
void bf_write::SeekToBit(int bit) { m_iCurBit = bit; }

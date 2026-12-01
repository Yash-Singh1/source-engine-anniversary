// Out-of-line SDK functions the adapters reach through inline header code. The engine links
// tier1 and provides them; the standalone link check gets these stubs.
#include "sdk_headers.h"

#ifdef X86B_SDK_STUBS

void bf_read::SetOverflowFlag() { m_bOverflow = true; }
const char *bf_write::GetDebugName() { return m_pDebugName; }
void bf_write::SeekToBit(int bit) { m_iCurBit = bit; }

// KeyValues conversion (runtime/sdk_conv.cpp) is not exercised without the engine.
#include <stdlib.h>
#define XB_KV_STUB(sig) sig { abort(); }
XB_KV_STUB(const wchar_t *KeyValues::GetWString(const char *, const wchar_t *))
XB_KV_STUB(void KeyValues::SetWString(const char *, const wchar_t *))
XB_KV_STUB(void KeyValues::deleteThis())
XB_KV_STUB(KeyValues::types_t KeyValues::GetDataType(const char *))
XB_KV_STUB(void KeyValues::SetStringValue(const char *))
XB_KV_STUB(void KeyValues::Clear())
XB_KV_STUB(int KeyValues::GetInt(const char *, int))
XB_KV_STUB(void *KeyValues::GetPtr(const char *, void *))
XB_KV_STUB(void KeyValues::SetInt(const char *, int))
XB_KV_STUB(void KeyValues::SetPtr(const char *, void *))
XB_KV_STUB(void KeyValues::SetName(const char *))
XB_KV_STUB(Color KeyValues::GetColor(const char *))
XB_KV_STUB(float KeyValues::GetFloat(const char *, float))
XB_KV_STUB(void KeyValues::SetColor(const char *, Color))
XB_KV_STUB(void KeyValues::SetFloat(const char *, float))
XB_KV_STUB(void KeyValues::AddSubKey(KeyValues *))
XB_KV_STUB(const char *KeyValues::GetString(const char *, const char *))
XB_KV_STUB(uint64 KeyValues::GetUint64(const char *, uint64))
XB_KV_STUB(void KeyValues::SetUint64(const char *, uint64))
XB_KV_STUB(KeyValues::KeyValues(const char *))
XB_KV_STUB(void KeyValues::operator delete(void *))
XB_KV_STUB(void *KeyValues::operator new(size_t))
XB_KV_STUB(const char *KeyValues::GetName() const)
#endif // X86B_SDK_STUBS

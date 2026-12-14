// Test-only interfaces for the bridge adapters. The same header is compiled for the i686
// test DLL (MSVC ABI, no CRT) and for the arm64 host test, and run through the generator
// (bridge/codegen/regen.sh test). Each declaration below exercises one ABI case.
#pragma once

typedef void *(*CreateInterfaceFn)(const char *pName, int *pReturnCode);

struct BtVector {
    float x, y, z;
};
struct BtColor {
    unsigned char r, g, b, a;
};
struct BtBig {
    int v[6];
    double d;
};

class IBtGuestCallback;
class IBtMulti;
class IBtBaseB;

// Implemented by the host, called by the guest (g2h).
// The Over() overloads are interleaved with other methods: MSVC groups an overload set at
// the slot of its first declaration (in reverse order), so guest slots differ from the
// declaration order the host uses.
class IBtHostService {
public:
    virtual int Version() = 0;
    virtual int Over(int v) = 0;
    virtual float Scale(float f, double d) = 0;
    virtual int Over(float v) = 0;
    virtual double Half(double v) = 0;
    virtual int Over(const char *s) = 0;
    virtual long long Add64(long long a, unsigned int b) = 0;
    virtual unsigned long long Mix64(unsigned long long a) = 0;
    virtual BtVector Cross(BtVector a, const BtVector &b) = 0;
    virtual BtColor Tint(BtColor c, int amount) = 0;
    virtual BtBig MakeBig(int seed) = 0;
    virtual void GetSize(int &w, int &h) = 0;
    virtual bool IsPositive(int v) = 0;
    virtual short Neg16(short v) = 0;
    virtual unsigned char Low8(unsigned int v) = 0;
    virtual const char *Name() = 0;
    virtual int Describe(char *buf, int maxlen) = 0;
    virtual int WideLen(const wchar_t *s) = 0;
    virtual void WideName(wchar_t *buf, int maxchars) = 0;
    virtual void Printf(const char *fmt, ...) = 0;
    virtual int Nested(IBtGuestCallback *cb, int depth) = 0;
    virtual IBtHostService *Self() = 0;
    virtual IBtGuestCallback *Echo(IBtGuestCallback *cb) = 0;
    virtual void *Query(const char *pName) = 0;
    virtual int TakesCallback(void (*fn)(int)) = 0;            // guest function -> host trampoline
    virtual int Unmarshallable(int **pp) = 0;                  // no policy: logged, returns 0
    virtual IBtMulti *FindMulti(IBtMulti **out, int count) = 0; // pointer-array out parameter
    virtual float SumVectors(const BtVector *v, int count) = 0;
    virtual IBtMulti *GetMulti() = 0;
    virtual int TakeB(IBtBaseB *b) = 0;
    virtual unsigned int ThreadCalls() = 0;
};

// Multiple inheritance: two vfptrs on both sides, at different offsets.
class IBtBaseA {
public:
    virtual int A1() = 0;
    virtual int A2(int v) = 0;
};
class IBtBaseB {
public:
    virtual int B1() = 0;
    virtual int B2(int x, int y) = 0;
};
class IBtMulti : public IBtBaseA, public IBtBaseB {
public:
    virtual int M1() = 0;
};

// Implemented by the guest, called by the host (h2g).
class IBtGuestCallback {
public:
    virtual ~IBtGuestCallback() {}
    virtual int Step(IBtHostService *svc, int depth) = 0;
    virtual float Weight(BtVector v) = 0;
    virtual double Ratio(int a, int b) = 0;
    virtual long long Big(long long v) = 0;
    virtual BtVector Offset(const BtVector &v, float d) = 0;
    virtual BtColor Shade(BtColor c) = 0;
    virtual int Over(int v) = 0;
    virtual int Over(const char *s) = 0;
    virtual void Fill(int *out, int count) = 0;
    virtual int Format(char *buf, int maxlen) = 0;
    virtual void Log(const char *fmt, ...) = 0;
    virtual unsigned int Counter() = 0;
    virtual bool Even(int v) = 0;
    virtual void Release() = 0;
    // Another guest object, fixed per object (annotated method cache, like
    // IServerEntity::GetCollideable).
    virtual IBtGuestCallback *Partner() = 0;
};

class IBtGuestRoot {
public:
    virtual bool Init(CreateInterfaceFn hostFactory) = 0;
    virtual int RunAll() = 0;
    virtual IBtGuestCallback *GetCallback() = 0;
    virtual IBtGuestCallback *NewCallback() = 0;
    virtual IBtMulti *GetMulti() = 0;
    virtual int CheckIdentity(IBtHostService *a, IBtHostService *b, IBtGuestCallback *mine) = 0;
    virtual int Destroyed() = 0;
    virtual int LastLog(char *buf, int maxlen) = 0;
    virtual int ThreadWork(int rounds) = 0;
};

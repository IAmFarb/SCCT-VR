#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Read-only access to the running engine's reflection data (Unreal Engine 2).
// The globals GNames and GObjObjects aren't exported, so they're found by their shape in the
// exe's .data section, and the UObject field layout of this licensee build is measured, not assumed.
namespace scctvr::ue {

struct Layout {
  uintptr_t gnames = 0;    // Address of the GNames TArray {FNameEntry** data, int num, int max}.
  uintptr_t gobjects = 0;  // Address of the GObjObjects TArray {UObject** data, int num, int max}.
  int nameEntryText = 0;   // Offset of the text inside an FNameEntry.
  bool namesWide = true;   // TCHAR = wchar_t (UNICODE build)?
  int objIndex = 4;        // UObject field offsets.
  int objOuter = -1;
  int objName = -1;
  int objClass = -1;
  int propArrayDim = -1;  // UProperty field offsets.
  int propElementSize = -1;
  int propOffset = -1;
};

// Finds the globals and measures the layout. Safe to call repeatedly; cheap once found.
bool Discover();
bool Ready();
const Layout& GetLayout();

int NameCount();
int ObjectCount();
std::string NameOf(int index);
uintptr_t ObjectAt(int index);  // 0 for empty slots or bad reads.
bool IsLive(uintptr_t obj);      // Still a registered object (not freed memory from an earlier level).

std::string ObjName(uintptr_t obj);
int32_t ObjNameIndex(uintptr_t obj);  // Its name's slot in the name table (-1 if unreadable): compare with NameIndices.
// The name table's slots whose text is `text`, ignoring case as the engine does (usually one; empty if no such name yet).
// Comparing ObjNameIndex against these is the same test as comparing ObjName's text, far cheaper in a loop over objects.
std::vector<int32_t> NameIndices(const std::string& text);
uintptr_t ObjClass(uintptr_t obj);
uintptr_t ObjOuter(uintptr_t obj);
std::string ObjPath(uintptr_t obj);  // Outer.Outer.Name

// Finds the first object with this name whose class has `className` (e.g. "Class", "Function").
uintptr_t FindObject(const std::string& name, const std::string& className, const std::string& outerName = "");
std::vector<uintptr_t> FindInstancesOf(uintptr_t cls, size_t max = 16);

// Object lookups (FindObject/FindProperty by name, FindInstancesOf by class) since the last call: how many, their time.
struct ScanStats {
  unsigned byName = 0, byClass = 0;
  double nameMs = 0, classMs = 0, worstMs = 0;
  std::string worst;  // What the slowest one looked for.
};
ScanStats TakeScanStats();

// Script properties. A UProperty's byte offset inside its owner's instances is found by measuring
// the UProperty layout once (Actor.Location/Rotation are 12 bytes apart, CollisionRadius/Height 4).
uintptr_t FindProperty(const std::string& className, const std::string& propName);
bool MeasurePropertyLayout();
int PropertyOffset(uintptr_t prop);  // -1 if unknown.
// Convenience: offset of Class.Prop in instances, cached by the caller.
int OffsetOf(const std::string& className, const std::string& propName);

// Bounds-checked memory read that never crashes the game (SEH-guarded).
bool SafeRead(uintptr_t address, void* out, size_t size);
template <typename T>
T Read(uintptr_t address, T fallback = T{}) {
  T value;
  return SafeRead(address, &value, sizeof(T)) ? value : fallback;
}
std::string HexDump(uintptr_t address, size_t bytes);

}  // namespace scctvr::ue

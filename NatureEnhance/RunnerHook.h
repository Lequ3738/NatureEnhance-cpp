#pragma once

// GM8.0 runner inline-hook plumbing and the RVA address table.
// Single source of truth for every runner offset used by ErrorTraceback.
// All RVAs and signatures were verified against the GM8.0 runner
// (empty-project.exe, image base 0x400000); see the IDA database there.

#include <cstddef>
#include <cstdint>

namespace gm80hook {

// ---- Detour targets ----
constexpr std::uint32_t RVA_CallOpDispatch = 0x126FC0; // sub_526FC0 (eax=ctx, edx=callNode, ecx=result), plain ret
constexpr std::uint32_t RVA_ShowError      = 0x13F44C; // ShowError  (eax=msg AnsiString, dl=fatal), plain ret
constexpr std::uint32_t RVA_ErrorDisplaySink = 0x13F2AC; // GM80_ErrorDisplaySink (eax=text AnsiString, dl=fatal) - final display funnel for every error text

// ScriptCallWrapper (sub_5290FC, RVA 0x1290FC) is deliberately NOT hooked:
// a trampoline on it froze the game (cause unknown); the dispatch hook above
// provides everything its error path needs. Only its 2-byte suppress patch
// (RVA_SuppressJnz below) is applied.
constexpr std::uint32_t RVA_ScriptCallWrap = 0x1290FC;

// ---- Variable-name resolver (see VarResolver.cpp) ----
// Shared resolver behind every variable_local_* / variable_global_* builtin:
// eax = GM AnsiString of the name -> eax = name id, plain ret. Both lookup
// tiers inside are linear string scans over all known names, so name-driven
// GML pays O(N) per call; the hook adds a byte-exact cache in front and
// delegates every unknown name to the original, keeping id assignment and the
// case-sensitive matching semantics untouched.
// The instruction boundary sits at offset 5 (push ebp/mov ebp,esp/push
// ecx/push ebx), so this site carries its own 5-byte detour - InlineHook's
// fixed 9-byte prologue replay would cut into the following mov.
constexpr std::uint32_t RVA_VarNameResolve = 0x1263D8; // sub_5263D8
inline constexpr unsigned char SIG_VarNameResolve[12] = {
    0x55, 0x8B, 0xEC, 0x51, 0x53, 0x89, 0x45, 0xFC, 0x8B, 0x45, 0xFC, 0xE8 };

// ---- Patch site: skip the native "In script <name>:" prepend on script failure ----
constexpr std::uint32_t RVA_SuppressJnz = 0x129248; // 75 3C (jnz) -> EB 3C (jmp)

// ---- Runner string helpers invoked through pointers ----
constexpr std::uint32_t RVA_LStrCatN = 0x005CB8; // eax=&destVar, edx=count, stack sources; push order == text order; callee-clean
constexpr std::uint32_t RVA_LStrClr  = 0x005934; // eax=&strVar

// Native implementation of show_error(str, fatal), identified via its
// SetFunction registration (edx operand at the "show_error" registration
// call). Used to skip the location block for intentional show_error calls:
// the runtime builtin table entry (+68) holds this pointer.
constexpr std::uint32_t RVA_ShowErrorImpl = 0x163B28;
inline constexpr unsigned char SIG_ShowErrorImpl[12] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x10, 0xDD, 0x42, 0x20, 0xD8, 0x1D, 0x4C };

// Decompresses a code object's stored source. The compiled exe does NOT keep
// source text plainly at [codeObj+0x0C] - it is a compressed stream, and the
// native error reporter decompresses it before counting lines. ABI:
// eax = code object, edx = &AnsiString-variable; the callee clears the
// variable first (safe to reuse) and returns with a plain ret.
constexpr std::uint32_t RVA_SourceDecompress = 0x143CB0; // sub_543CB0
inline constexpr unsigned char SIG_SourceDecompress[12] = {
    0x53, 0x56, 0x8B, 0xF2, 0x8B, 0xD8, 0x8B, 0xD6, 0x8B, 0x43, 0x0C, 0xE8 };

// ---- DefaultArray write path (see DefaultArray.cpp) ----
// The write inner behind variable_local_array_set/array2_set (both builtins
// funnel into it after their own index checks): eax = self instance, edx =
// name id, ecx = flat index (2D flat = 32000*row + col), ebx = writable
// RValue block whose +0 type byte gets set to 1, stack = value RValue.
// Callee-clean single stack arg. Instance variable list shape (walked by the
// same function): {entries* @+4, count @+8}, entry stride 0x28, id at +0.
constexpr std::uint32_t RVA_INNER_VarLocalSet = 0x125E20;
inline constexpr unsigned char SIG_INNER_VarLocalSet[10] = {
    0x55, 0x8B, 0xEC, 0x53, 0x56, 0x57, 0x8B, 0xF0, 0x81, 0xFA };

// ---- Runner string literals reused as concat sources ----
constexpr std::uint32_t RVA_LitInScript = 0x129300; // "In script "
constexpr std::uint32_t RVA_LitColon    = 0x129314; // ":"
constexpr std::uint32_t RVA_LitCR       = 0x129320; // "\r"

// ---- Runtime globals ----
constexpr std::uint32_t RVA_ScriptResArray  = 0x18F13C; // dword: script resource* array; [res+8]=code object
constexpr std::uint32_t RVA_ScriptNameArray = 0x18F140; // dword: AnsiString name array
constexpr std::uint32_t RVA_ScriptCount     = 0x18F144; // dword
constexpr std::uint32_t RVA_ErrorInProgress = 0x18F194; // byte: set while a code error text is being assembled
constexpr std::uint32_t RVA_ErrBufVarPtr    = 0x18FC98; // dword: address of the error-text AnsiString variable
constexpr std::uint32_t RVA_BuiltinTable    = 0x18FBE8; // DOUBLE indirection: dword here -> array variable -> heap entries (same as the dispatcher's resolution)

// ---- Error dialog switch ----
// Runtime copy of the "display error messages" game setting (the settings
// loader seeds it, so the byte mirrors the packaged game's setting).
// GM80_ErrorDisplaySink shows error text only while the byte is nonzero;
// clearing it suppresses every error dialog - including the one
// execute_string() raises for code that fails to compile - while
// error_occurred / error_last still report the failure to GML.
// Writers must verify the pointer slot below equals
// base+RVA_ErrorMsgEnabled first and write nothing on mismatch.
constexpr std::uint32_t RVA_ErrorMsgEnabled  = 0x18D458; // byte: 1 = display error messages
constexpr std::uint32_t RVA_pErrorMsgEnabled = 0x18FA58; // dword: ErrorDisplaySink's pointer to the flag

// ---- Builtin table entry ----
constexpr std::uint32_t OFF_BuiltinFnPtr    = 0x44; // [entry+0x44] = implementation function pointer

// ---- Struct offsets ----
constexpr std::uint32_t OFF_CtxCodeObj   = 0x0C; // [ctx+0x0C]    = code object of the executing code
constexpr std::uint32_t OFF_CodeSource   = 0x0C; // [codeObj+0x0C] = stored (compressed) source AnsiString
constexpr std::uint32_t OFF_NodeFuncId   = 0x04; // [callNode+0x04] = function id
constexpr std::uint32_t OFF_NodePos      = 0x30; // [callNode+0x30] = 1-based char position of the call site
constexpr std::uint32_t OFF_ScriptResCode = 0x08; // [scriptRes+0x08] = the script body's code object itself
                                                 // (verified via sub_528B3C: codeObj+4=type, +8=compiled, +0xC=source)

// ---- Function id ranges ----
constexpr std::uint32_t FID_SCRIPT_BASE = 100000; // 100000..499999: script, id-100000 = script index
constexpr std::uint32_t FID_EXT_BASE    = 500000; // >= 500000: extension function

// ---- Expected bytes at the detour/patch sites (GM8.0 runner) ----
inline constexpr unsigned char SIG_CallOpDispatch[16] = {
    0x55, 0x8B, 0xEC, 0x81, 0xC4, 0x58, 0xFE, 0xFF, 0xFF, 0x53, 0x56, 0x57, 0x33, 0xDB, 0x89, 0x9D };
inline constexpr unsigned char SIG_ScriptCallWrap[16] = {
    0x55, 0x8B, 0xEC, 0x81, 0xC4, 0x6C, 0xFE, 0xFF, 0xFF, 0x53, 0x56, 0x57, 0x33, 0xDB, 0x89, 0x9D };
inline constexpr unsigned char SIG_ShowError[16] = {
    0x55, 0x8B, 0xEC, 0x33, 0xC9, 0x51, 0x51, 0x51, 0x51, 0x51, 0x51, 0x51, 0x51, 0x53, 0x8B, 0xDA };
inline constexpr unsigned char SIG_ErrorDisplaySink[16] = {
    0x55, 0x8B, 0xEC, 0x81, 0xC4, 0x2C, 0xFE, 0xFF, 0xFF, 0x53, 0x56, 0x57, 0x88, 0x55, 0xFB, 0x89 };
inline constexpr unsigned char SIG_SuppressJnz[2] = { 0x75, 0x3C };
inline constexpr unsigned char PATCH_SuppressJmp[2] = { 0xEB, 0x3C };

// ---- Frame animation-section guard (see FrameSortGuard.cpp) ----
// GM80_RunFrame's animation section walks the room instance array by index
// and fires Animation End; the frame's draw driver hangs off that event, and
// every ScreenRegion entry sorts the same array by depth in place. An
// instance created earlier in the frame leaves the array unsorted, so the
// sort permutes it mid-walk and shifted instances are visited twice in one
// frame (the frame renders twice and one-shot draw gates are consumed).
constexpr std::uint32_t RVA_InstArraySort          = 0x0AEF24; // GM80_InstArraySortByDepth (room argument in eax)
constexpr std::uint32_t RVA_SortCallInScreenRegion = 0x0BF861; // its only call site, in ScreenRegion
constexpr std::uint32_t RVA_ViewSpeedAdvance       = 0x0AF130; // GM80_ViewSpeedAdvance (last call before the walk)
constexpr std::uint32_t RVA_FrameViewAdvanceCall   = 0x13E75E; // call GM80_ViewSpeedAdvance in GM80_RunFrame
constexpr std::uint32_t RVA_FrameEndFn             = 0x113EC8; // sub_513EC8, the frame function's last call
constexpr std::uint32_t RVA_FrameEndCall           = 0x13E803; // call sub_513EC8 in GM80_RunFrame
constexpr std::uint32_t RVA_CurRoomPtr             = 0x18FAC4; // dword: address of the current-room pointer variable

inline constexpr unsigned char SIG_InstArraySort[16] = {
    0x53, 0x56, 0x57, 0x55, 0x8B, 0xC8, 0xB2, 0x01, 0x8B, 0x71, 0x68, 0x83, 0xEE, 0x02, 0x85, 0xF6 };
inline constexpr unsigned char SIG_SortCallInScreenRegion[5] = { 0xE8, 0xBE, 0xF6, 0xFE, 0xFF };
inline constexpr unsigned char SIG_FrameViewAdvanceCall[5] = { 0xE8, 0xCD, 0x09, 0xF7, 0xFF };
inline constexpr unsigned char SIG_FrameEndCall[5] = { 0xE8, 0xC0, 0x56, 0xFD, 0xFF };

// ---- Sprite resource internals (frame-range duplication, see SpriteTools.cpp) ----
// The runner builds its GML sprite_duplicate (INNER_sprite_duplicate) as:
// grow the storage's two parallel arrays, name the slot, Delphi-construct a
// sprite object, then GM80_SpriteAssign copies scalars + per-frame data and
// finally pushes the frames onto texture pages. A frame-range duplicate is
// the same sequence with a subset loop in place of the full Assign.
// Field layout cross-validated twice: GMAPI's GMSPRITE_NEW/GMSPRITESTORAGE
// and the GM80_SpriteAssign disassembly agree offset for offset.
constexpr std::uint32_t RVA_SpriteStorage        = 0x18D3D4; // GMSPRITESTORAGE {sprites; names; arraySize} (== GMAPI GM80_ADDRESS_STORAGE_SPRITES)
constexpr std::uint32_t RVA_gm_array_grow        = 0x006F20; // (eax=&arrayVar, edx=info, ecx=1, stack=newCount)
constexpr std::uint32_t RVA_SpriteNamePrep       = 0x00A8F4; // (eax=index, edx=&outInt); outInt feeds NameAssign's ecx
constexpr std::uint32_t RVA_SpriteNameAssign     = 0x005C44; // (eax=&AnsiString var, edx=AnsiString literal, ecx=from NamePrep)
constexpr std::uint32_t RVA_SpriteReleaseFields  = 0x00A5E08; // (eax=sprite) frees existing arrays; no-op on a fresh object
constexpr std::uint32_t RVA_SpriteObjCreate      = 0x00A5D98; // Delphi ctor: (eax=VMT, dl=1) -> eax=new sprite object
constexpr std::uint32_t RVA_SpriteFrameDuplicate = 0x0088108; // (eax=frame VMT, dl=1, ecx=srcFrame) -> eax=new frame
constexpr std::uint32_t RVA_SpriteMaskDuplicate  = 0x00899D8; // (eax=mask VMT, dl=1, ecx=srcMask) -> eax=new mask
constexpr std::uint32_t RVA_SpriteUploadTextures = 0x00A599C; // (eax=sprite) packs every frame onto texture pages, fills textureIds
constexpr std::uint32_t RVA_LitNewsprite         = 0x00A68F8; // "__newsprite" AnsiString literal (the runner's own duplicate name)
// Class VMTs and per-array descriptors, dereferenced/loaded at call time:
constexpr std::uint32_t RVA_SpriteClassVMT = 0x00A4A3C;
constexpr std::uint32_t RVA_FrameClassVMT  = 0x0087FA0;
constexpr std::uint32_t RVA_MaskClassVMT   = 0x00898F0;
constexpr std::uint32_t RVA_FrameArrayInfo = 0x00A49C4;
constexpr std::uint32_t RVA_MaskArrayInfo  = 0x00A49EC;
constexpr std::uint32_t RVA_SpriteArrInfo  = 0x00A6164;
constexpr std::uint32_t RVA_NameArrInfo    = 0x00A6188;

inline constexpr unsigned char SIG_gm_array_grow[6]        = { 0x54, 0x83, 0x04, 0x24, 0x04, 0xE8 };
inline constexpr unsigned char SIG_SpriteNamePrep[6]       = { 0x56, 0x89, 0xE6, 0x83, 0xEC, 0x10 };
inline constexpr unsigned char SIG_SpriteNameAssign[6]     = { 0x85, 0xD2, 0x74, 0x61, 0x85, 0xC9 };
inline constexpr unsigned char SIG_SpriteReleaseFields[6]  = { 0x53, 0x56, 0x57, 0x83, 0xC4, 0xF0 };
inline constexpr unsigned char SIG_SpriteObjCreate[6]      = { 0x53, 0x56, 0x84, 0xD2, 0x74, 0x08 };
inline constexpr unsigned char SIG_SpriteFrameDuplicate[6] = { 0x53, 0x56, 0x84, 0xD2, 0x74, 0x08 };
inline constexpr unsigned char SIG_SpriteMaskDuplicate[8]  = { 0x55, 0x8B, 0xEC, 0x83, 0xC4, 0xF4, 0x53, 0x56 };
inline constexpr unsigned char SIG_SpriteUploadTextures[8] = { 0x53, 0x56, 0x57, 0x55, 0x8B, 0xD8, 0x8B, 0xC3 };

// Runtime base of the game executable (0x400000 unless relocated).
std::uint8_t* base();

// Inline hook: 5-byte rel32 jmp detour on the target plus a thunk that
// replays the relocated 9-byte prologue and jumps back to target+9.
class InlineHook {
public:
    // Verifies the expected signature before touching anything; on mismatch
    // (foreign runner version) it returns false and writes no memory.
    bool install(std::uint32_t rva, const unsigned char* expectSig, std::size_t sigLen, void* detourFn);
    void uninstall();
    bool installed() const { return thunk_ != nullptr; }

    // Address to call to execute the original function (original ABI).
    void* target() const { return thunk_; }

private:
    static constexpr std::size_t kPrologueLen = 9;

    std::uint8_t* target_ = nullptr;
    std::uint8_t* thunk_ = nullptr;
    unsigned char orig_[kPrologueLen] = {};
};

// Verifies then applies a small byte patch.
bool patchBytes(std::uint32_t rva, const unsigned char* expect, const unsigned char* repl, std::size_t len);

} // namespace gm80hook

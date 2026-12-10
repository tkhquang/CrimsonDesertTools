#ifndef TRANSMOG_AOB_RESOLVER_HPP
#define TRANSMOG_AOB_RESOLVER_HPP

// LiveTransmog-local AOB candidate ladders plus the declarative anchor registry for the mod.
//
// The roles both mods share live in cdcore/anchors.hpp. Only the LiveTransmog-only roles are declared here. Every
// table, shared or local, enters the registry below as the `site` of an AnchorKind::RipGlobal entry.
// resolve_all_anchors() resolves the whole table in one parallel pass at startup. anchor_address() then hands each
// resolved address, or 0 on a miss, to the call sites.
//
// The engine image carries no RTTI for its own gameplay classes, so no role here can resolve by class name. Every one
// needs a byte ladder (or a string xref).
//
// Naming convention (unified across both mods):
//   <RoleName>_P<N>_<AnchorDescriptor>
// See cdcore/anchors.hpp for the full convention and authoring rules.

#include <cdcore/anchors.hpp>

#include <DetourModKit/anchor.hpp>
#include <DetourModKit/scan.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Transmog
{
    using CDCore::anchors::Candidate;
    using CDCore::anchors::Pattern;

    /**
     * @brief SafeTearDown - scene-graph tear-down that retires a matched part without mutating the authoritative
     *        equip table at auth_table::CONTAINER_PTR_OFFSET. Used by the two-phase transmog apply in
     *        real_part_tear_down.
     *
     * The prologue alone is not unique, so P1 runs past it into the body.
     *
     * @warning EVERY row here MUST carry the component chain walk `[this+0x08] -> +0x68 -> +0x40`. Those three
     *          game-owned field offsets are this function's identity. No unrelated function reproduces them.
     * @warning A row built only from opcodes and register moves (a stack-alloc, a word-argument extract, a register
     *          move) is not an identifier. The image contains unrelated vtable methods that open with exactly that
     *          shape, their walk-backs land on their own real entries, so an entry-plausibility check cannot catch
     *          the mistake, and the wrong function returns harmlessly without detaching anything. The symptom is
     *          purely visual and easy to blame on mod logic: the real part keeps rendering underneath the
     *          transmogged one, and a slot that goes from "no transmog" to "transmog" silently does nothing.
     * @note Prefer losing the cascade to matching the wrong function.
     */
    inline const Candidate SAFE_TEAR_DOWN_CANDIDATES[] = {
        // P1 - full prologue through the component chain walk, entry-anchored. The two leading spills are pinned. A
        // bounded gap spans whatever spills and pushes follow them, because the compiler moves registers between the
        // spill block and the push run from build to build. The word-argument extract and the this-capture
        // wildcard their register bits, and the chain walk carries the identity. The row wildcards both frame
        // immediates.

        // 48 89 5C 24 10            mov [rsp+0x10], rbx
        // 48 89 74 24 18            mov [rsp+0x18], rsi
        // [8-24]                    remaining spills and pushes (push rbp / rdi / r12 / r14 / r15)
        // 48 8D AC 24 ?? ?? ?? ??   lea rbp, [rsp-d32]
        // 48 81 EC ?? ?? ?? ??      sub rsp, imm32
        // 4? 0F B7 ?0               movzx r14d, r8w
        // 4? 8B ?1                  mov rsi, rcx
        // 48 8B 41 08               mov rax, [rcx+0x8]
        // 48 8B 58 68               mov rbx, [rax+0x68]
        // 4C 8B ?? 40               mov r15, [rbx+0x40]
        // 4D 85                     test r15, r15 (truncated)
        Candidate::direct(
            "SafeTearDown_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 10 48 89 74 24 18 [8-24] 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 4? 0F B7 ?0 "
                "4? 8B ?1 48 8B 41 08 48 8B 58 68 4C 8B ?? 40 4D 85"
            )
        ),

        // P2 - post-alloca anchor, extended through the component chain walk so it cannot match a function that
        // merely shares the stack-alloc and the word-argument extract. anchors at function start + 0x1A (two 5-byte
        // spills, five pushes, an 8-byte frame lea).

        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        // 4? 0F B7 ?0            movzx r14d, r8w
        // 4? 8B ?1               mov rsi, rcx
        // 48 8B 41 08            mov rax, [rcx+0x8]
        // 48 8B 58 68            mov rbx, [rax+0x68]
        Candidate::direct(
            "SafeTearDown_P2_PostAlloca",
            Pattern::literal("48 81 EC ?? ?? ?? ?? 4? 0F B7 ?0 4? 8B ?1 48 8B 41 08 48 8B 58 68"),
            -0x1a
        ),

        // P3 - the chain walk alone, past the whole prologue: capture the this-pointer, load the component at
        // [this+0x08], take its sub-object at +0x68, take that object's list head at +0x40, and reject an empty list.
        // Every displacement is a game-struct field, so the pattern survives any prologue reshuffle, but the
        // walk-back does not: it anchors at function start + 0x25.
        //
        // The two moves are loosened differently. The first wildcards only its REX prefix, so it still pins the
        // destination's low three bits. The second wildcards its whole ModRM and is destination-agnostic. Tighten or
        // loosen either one deliberately - they are not equivalent.

        // ?? 8B F1      mov rsi, rcx
        // 48 8B 41 08   mov rax, [rcx+0x8]
        // 48 8B 58 68   mov rbx, [rax+0x68]
        // 4C 8B ?? 40   mov reg, [reg+0x40]
        // 4D 85         test r15, r15 (truncated)
        Candidate::direct(
            "SafeTearDown_P3_ComponentChainWalk",
            Pattern::literal("?? 8B F1 48 8B 41 08 48 8B 58 68 4C 8B ?? 40 4D 85"),
            -0x25
        ),
    };

    /**
     * @brief SubTranslator - SlotPopulator's item -> slot resolver, `f(a1, item_id) -> slot handle` (0xFFFF when the
     *        item cannot be placed). Serves two callers in LT, which is why there is one cascade and not two.
     *
     * @details Called, not hooked. It is the FIRST thing SlotPopulator does, and a 0xFFFF makes SlotPopulator bail
     *          before equipping anything, so LT calls it directly to ask whether a carrier can be placed at all
     *          rather than inferring that from a failed apply. It tries an actor-side lookup, then falls back to a
     *          per-character item -> slot table.
     *
     *          Its entry block is also the first hop of the chain that walks to the iteminfo global, which the mod
     *          uses to build the stable item-name table at init. See item_name_table.cpp for the full 4-step chain.
     *
     *          Both roles resolve to the same address. Do not add a second cascade for the resolver role, because
     *          two cascades onto one function drift apart and only one of them gets re-anchored on patch day.
     */
    inline const Candidate SUB_TRANSLATOR_CANDIDATES[] = {
        // Both scratch-buffer leas change encoding with the frame shape. The first (`lea rdx`, the address of the
        // homed item id) is rbp-relative (`48 8D 55 ??`) under an rbp frame and rax-relative (`48 8D 50 ??`) under the
        // `mov rax,rsp` frame. Both forms are 4 bytes, so P2 wildcards its ModRM and displacement. The second (`lea
        // rcx`) is rsp-relative (`48 8D 4C 24 ??`, 5 bytes) or rbp-relative (`48 8D 4D ??`, 4 bytes), so P2 and P3 keep
        // its `4?` ModRM nibble and span the SIB and displacement with a `[1-2]` gap. P1 pins the current encoding for
        // a precise match. If this cascade breaks, look at those ModRM bytes first.

        // Entry layout, with the byte lengths that produce the walk-backs below. The frame is the `mov rax,rsp` shape,
        // so the homed item id is reached as `[rax+0x10]`:
        //     +0x00  48 8B C4               mov rax, rsp
        //     +0x03  48 89 58 08            rbx spill
        //     +0x07  48 89 70 18            rsi spill
        //     +0x0B  66 89 50 10            item id (dx) home
        //     +0x0F  57                     push rdi
        //     +0x10  48 81 EC ?? ?? ?? ??   sub rsp, imm32
        //     +0x17  48 8B F9 ...           <- P2 anchors here, so -0x17
        //     +0x2F  48 8B D0 ...           <- P3 anchors here, so -0x2F
        // A frame-shape change moves both walk-backs together. The compiler emits this function with either the rbp
        // frame or the `mov rax,rsp` frame, and the choice changes between builds. Re-measure both walk-backs against
        // P1 whenever the prologue changes, because a stale walk-back lands mid-instruction and the entry check
        // rejects it.

        // P1 - full prologue through the scratch-buffer preparation. The row wildcards the stack-alloc size and both
        // frame displacements.

        // 48 8B C4               mov rax, rsp
        // 48 89 58 08            mov [rax+0x8], rbx
        // 48 89 70 18            mov [rax+0x18], rsi
        // 66 89 50 10            mov [rax+0x10], dx
        // 57                     push rdi
        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        // 48 8B F9               mov rdi, rcx
        // 41 B8 01 00 00 00      mov r8d, 0x1
        // 48 8D 50 ??            lea rdx, [rax+d8]
        // 48 8D 4C 24 ??         lea rcx, [rsp+d8]
        Candidate::direct(
            "SubTranslator_P1_FullPrologue",
            Pattern::literal(
                "48 8B C4 48 89 58 08 48 89 70 18 66 89 50 10 57 48 81 EC ?? ?? ?? ?? 48 8B F9 "
                "41 B8 01 00 00 00 48 8D 50 ?? 48 8D 4C 24 ??"
            )
        ),

        // P2 - post-alloca anchor. Same body shape as P1 without the prologue, with both leas loosened as described
        // above. The anchor sits at function start + 0x17, so the walk-back is -0x17.

        // 48 8B F9            mov rdi, rcx
        // 41 B8 01 00 00 00   mov r8d, 0x1
        // 48 8D ?? ??         lea rdx, [rax+d8]
        // 48 8D 4?            lea rcx, [rsp+d8] (ModRM)
        // [1-2]               its SIB and displacement
        // E8                  call <rel32>
        Candidate::direct(
            "SubTranslator_P2_PostAlloca",
            Pattern::literal("48 8B F9 41 B8 01 00 00 00 48 8D ?? ?? 48 8D 4? [1-2] E8"),
            -0x17
        ),

        // P3 - post-call tail, past the scratch-buffer preparation block and both of its leas. Shape: the two chained
        // calls, the `movzx ebx,ax` result capture, and the `cmp bx,0xFFFF` sentinel test. The scratch-buffer lea
        // between the calls takes the same `4? [1-2]` loosening as P2. It anchors at function start + 0x2F, so the
        // walk-back is -0x2F.

        // 48 8B D0         mov rdx, rax
        // 48 8B CF         mov rcx, rdi
        // E8 ?? ?? ?? ??   call <rel32>
        // 0F B7 D8         movzx ebx, ax
        // 48 8D 4?         lea rcx, [rsp+d8] (ModRM)
        // [1-2]            its SIB and displacement
        // E8 ?? ?? ?? ??   call <rel32>
        // 66 83 FB FF      cmp bx, -0x1
        Candidate::direct(
            "SubTranslator_P3_PostCallTail",
            Pattern::literal("48 8B D0 48 8B CF E8 ?? ?? ?? ?? 0F B7 D8 48 8D 4? [1-2] E8 ?? ?? ?? ?? 66 83 FB FF"),
            -0x2f
        ),
    };

    /**
     * @brief InitSwapEntry - initializes the swap-entry structure to default sentinel values (-1 / 0). Called by the
     *        mod immediately before each SlotPopulator invocation. Find it through the SlotPopulator call sites:
     *        `call InitSwapEntry` immediately precedes `call SlotPopulator`.
     *
     * Signature (x64 __fastcall):
     *   __int64 InitSwapEntry(__int64 dest)
     *
     * The cascade resolves it by AOB rather than by a hardcoded RVA, so it survives code drift in earlier .text
     * sections across game patches. The compiler can fold `mov rax,-1 ; mov [rcx],rax` (7+3 bytes) into a single
     * `mov qword [rcx],-1` (`48 C7 01 FF FF FF FF`) and reshuffle the sentinel-store offsets. That fold breaks every
     * candidate that pins the unfolded form.
     */
    inline const Candidate INIT_SWAP_ENTRY_CANDIDATES[] = {
        // Entry layout, with the byte lengths that produce each walk-back:
        //     +0x00  48 89 4C 24 08                     arg-home spill
        //     +0x05  53                                 push rbx
        //     +0x06  48 83 EC 20
        //     +0x0A  48 8B D9                           mov rbx,rcx
        //     +0x0D  48 C7 01 FF FF FF FF               <- P2 anchors here, so -0x0D
        //     +0x14  B9 FF FF 00 00                     mov ecx,0FFFFh
        //     +0x19  66 89 4B 08                        <- P3 anchors here, so -0x19
        //     +0x1D  33 D2 / the zero stores through +0x58
        //
        // The function immediately after this one in the image is a sibling constructor that runs the same sentinel
        // stores with a caller-supplied slot word (`movzx eax,word [rdx]`) in place of the 0xFFFF constant. Every row
        // here keeps the constant load or the store of it, which is what tells the two apart.

        // P1 - true prologue through the first two sentinel writes. P1 and P2 both pin the 0xFFFF constant load, so
        // a different encoding of it costs both rows. P3 holds no register at all and is the row that survives that.

        // 48 89 4C 24 08         mov [rsp+0x8], rcx
        // 53                     push rbx
        // 48 83 EC 20            sub rsp, 0x20
        // 48 8B D9               mov rbx, rcx
        // 48 C7 01 FF FF FF FF   mov qword [rcx], -1
        // B9 FF FF 00 00         mov ecx, 0xFFFF
        // 66 89 4B 08            mov [rbx+0x8], cx
        Candidate::direct(
            "InitSwapEntry_P1_FullPrologue",
            Pattern::literal("48 89 4C 24 08 53 48 83 EC 20 48 8B D9 48 C7 01 FF FF FF FF B9 FF FF 00 00 66 89 4B 08")
        ),

        // P2 - init-body anchor with no prologue head: mov qword [rcx],-1 / mov reg,0xFFFF / mov [base+8],reg16 /
        // xor edx,edx. anchors at function start + 0x0D. Survives a prologue reshuffle that leaves the sentinel writes
        // intact. The constant load's register nibble is wildcarded, so a legacy-register reallocation keeps it.

        // 48 C7 01 FF FF FF FF   mov qword [rcx], -1
        // B? FF FF 00 00         mov ecx, 0xFFFF
        // 66 89 ?? 08            mov [rbx+0x8], cx
        // 33 D2                  xor edx, edx
        Candidate::direct(
            "InitSwapEntry_P2_SentinelBody",
            Pattern::literal("48 C7 01 FF FF FF FF B? FF FF 00 00 66 89 ?? 08 33 D2"),
            -0x0d
        ),

        // P3 - the 0xFFFF store and the sentinel run behind it, past both the prologue and the constant load. Shape:
        // the u16 store at +0x08, the zeroing xor, the zero stores at +0x18 / +0x20 / +0x28, and the -1 store at
        // +0x30. Every DISPLACEMENT here is a struct field offset or a fixed sentinel and every register is
        // wildcarded. The sibling constructor's run breaks this window with an extra store at +0x10. anchors at
        // function start + 0x19.

        // 66 89 ?? 08               mov [rbx+0x8], cx
        // 33 ??                     xor edx, edx
        // 48 89 ?? 18               mov [rbx+0x18], rdx
        // 48 89 ?? 20               mov [rbx+0x20], rdx
        // 48 89 ?? 28               mov [rbx+0x28], rdx
        // 48 C7 ?? 30 FF FF FF FF   mov qword [rbx+0x30], -1
        Candidate::direct(
            "InitSwapEntry_P3_SentinelRunTail",
            Pattern::literal("66 89 ?? 08 33 ?? 48 89 ?? 18 48 89 ?? 20 48 89 ?? 28 48 C7 ?? 30 FF FF FF FF"),
            -0x19
        ),
    };

    /**
     * @brief SlotTagToHandle: `f(a1, out_u16, slot_tag, flag)`, the tag-to-handle translation every direct
     *        PartSlotRefresh call needs.
     * @details Walks the part records in the container the engine reaches through `mov rax,[a1+X]`, matches
     *          `record+0xC8 == slot_tag`, and writes `record+8` (the slot HANDLE) to *out. It writes 0xFFFF when the
     *          tag is not present.
     *
     *          PartSlotRefresh takes its two slot arguments in DIFFERENT namespaces: the first is a tag (matched
     *          against bucket keys and record+0xC8), the second is a handle (dereferenced through a lookup). Passing
     *          a tag for the second faults. This is how the handle is obtained.
     *
     *          The rest of the walk is stated literally and does not move with the container displacement: array
     *          base at container+0x08, live count at container+0x10, entry stride 0xD0, slot tag at entry+0xC8, and
     *          0xFFFF written to *out when the tag is absent.
     * @warning The container displacement X is the one operand the engine renumbers, and it moves on its own while
     *          every other byte of the function holds, so the rows wildcard it rather than pin it. The same
     *          displacement is mirrored by auth_table::CONTAINER_PTR_OFFSET, whose header explains why a stale copy
     *          fails silently rather than loudly. Update both together.
     */
    inline const Candidate SLOT_TAG_TO_HANDLE_CANDIDATES[] = {
        // Entry layout, with the byte lengths that produce the walk-backs below:
        //     +0x00  three register spills (rbx, rbp, rsi), 5 bytes each
        //     +0x0F  57                     push rdi
        //     +0x10  48 83 EC ??            sub rsp, imm8
        //     +0x14  48 8B 81 ?? 00 00 00   container load
        //     +0x1B  48 8B FA / 48 8B E9    argument shuffle
        //     +0x21  48 8B 58 08 ...        <- P2 anchors here, so -0x21
        //     +0x56  66 C7 07 FF FF ...     <- P3 anchors here, so -0x56
        // The register that parks a1 is compiler-owned (rbp or r14), and that choice decides whether the prologue
        // pushes rdi alone or spills rdi and pushes r14, which moves P2. Re-measure both walk-backs against P1
        // whenever the prologue changes.

        // P1 - full prologue: the spills, the push run, the frame, then the container load and the argument shuffle.
        // The a1 park keeps only its REX nibble and opcode, since its register is the compiler's choice. The rdi save
        // is the same choice: `push rdi` alone (1 byte) when a1 parks in rbp, or `mov [rsp+0x20],rdi ; push r14` (7
        // bytes) when it parks in r14. A `[1-7]` gap spans both, so P1 survives that flip.

        // 48 89 5C 24 08         mov [rsp+0x8], rbx
        // 48 89 6C 24 10         mov [rsp+0x10], rbp
        // 48 89 74 24 18         mov [rsp+0x18], rsi
        // [1-7]                  push rdi, or the rdi spill and push r14
        // 48 83 EC ??            sub rsp, imm8
        // 48 8B 81 ?? 00 00 00   mov rax, [rcx+d32]
        // 48 8B FA               mov rdi, rdx
        // 4? 8B ??               mov rbp, rcx
        Candidate::direct(
            "SlotTagToHandle_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 [1-7] 48 83 EC ?? 48 8B 81 ?? 00 00 00 48 8B FA 4? 8B ??"
            )
        ),

        // P2 - the record-walk setup, entirely past the prologue: base/count reads, the stride multiply and the
        // end-pointer form. Independent of the prologue AND of the container displacement, so it is the row that
        // survives a renumbered container. It anchors at function start + 0x21.

        // 48 8B 58 08            mov rbx, [rax+0x8]
        // 8B 40 10               mov eax, [rax+0x10]
        // 4C 69 D0 ?? ?? ?? ??   imul r10, rax, imm32
        // 4C 03 D3               add r10, rbx
        // 49 3B DA               cmp rbx, r10
        Candidate::direct(
            "SlotTagToHandle_P2_RecordWalkSetup",
            Pattern::literal("48 8B 58 08 8B 40 10 4C 69 D0 ?? ?? ?? ?? 4C 03 D3 49 3B DA"),
            -0x21
        ),

        // P3 - the not-found tail: the 0xFFFF sentinel store into *out followed by the register restores and the
        // frame teardown. Branch-free, and past the whole search loop, so a rewrite of the loop body cannot reach it.
        // The rdi restore exists only on a build that spills rdi instead of a push, so it sits in a `[0-5]` gap.
        // anchors at function start + 0x56.

        // 66 C7 07 FF FF   mov word [rdi], 0xFFFF
        // 48 8B 5C 24 ??   mov rbx, [rsp+d8]
        // 48 8B C7         mov rax, rdi
        // [0-5]            mov rdi, [rsp+d8] (when rdi was spilled)
        // 48 8B 6C 24 ??   mov rbp, [rsp+d8]
        // 48 8B 74 24 ??   mov rsi, [rsp+d8]
        // 48 83 C4         add rsp, imm8 (truncated)
        Candidate::direct(
            "SlotTagToHandle_P3_SentinelTail",
            Pattern::literal("66 C7 07 FF FF 48 8B 5C 24 ?? 48 8B C7 [0-5] 48 8B 6C 24 ?? 48 8B 74 24 ?? 48 83 C4"),
            -0x56
        ),
    };

    /**
     * @brief PartSlotRefresh: the per-slot rebuild SlotPopulator calls last, as `f(a1, slot_a, slot_b, swap_entry)`.
     * @details Every record it builds is keyed by its SECOND argument, which SlotPopulator fills with the slot
     *          DERIVED FROM THE ITEM. For a paired slot that derivation is identical for both halves (both rings are
     *          type_code 0x000a, both earrings 0x0008), so an apply to the second half filed its entry under the right
     *          slot and then rebuilt the first one. Calling this directly with the intended slot in both argument
     *          positions is what refreshes the half the engine otherwise skips.
     */
    inline const Candidate PART_SLOT_REFRESH_CANDIDATES[] = {
        // P1 - full prologue: the two stack spills, the distinctive `mov [rsp+18h], r8w` (a WORD-sized argument
        // spill, rare on its own), the five pushes, then the large-frame alloca setup.

        // 48 89 5C 24 10            mov [rsp+0x10], rbx
        // 48 89 74 24 20            mov [rsp+0x20], rsi
        // 66 44 89 44 24 18         mov [rsp+0x18], r8w
        // 55                        push rbp
        // 57                        push rdi
        // 41 54                     push r12
        // 41 56                     push r14
        // 41 57                     push r15
        // 48 8D AC 24 ?? ?? ?? ??   lea rbp, [rsp-d32]
        // B8 ?? ?? ?? ??            mov eax, imm32
        // E8 ?? ?? ?? ??            call <rel32>
        // 48 2B E0                  sub rsp, rax
        // 49 8B F1                  mov rsi, r9
        Candidate::direct(
            "PartSlotRefresh_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 10 48 89 74 24 20 66 44 89 44 24 18 55 57 41 54 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? "
                "B8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 2B E0 49 8B F1"
            )
        ),

        // P2 - post-alloca shuffle: rsi=r9 (swap_entry), the two WORD argument extractions, rcx=a1, then the scratch
        // lea/call/nop and the part-record count load. The shuffle ALONE is not unique - it also occurs in an
        // unrelated function - so the row deliberately runs on through the call into `mov edx,[r14+<countOff>]`. The
        // row wildcards the lea and call displacements and the count field offset. Only opcodes carry the match.

        // 49 8B F1               mov rsi, r9
        // 41 0F B7 D8            movzx ebx, r8w
        // 0F B7 FA               movzx edi, dx
        // 4C 8B F1               mov r14, rcx
        // 48 8D 8D ?? ?? ?? ??   lea rcx, [rbp+d32]
        // E8 ?? ?? ?? ??         call <rel32>
        // 90                     nop
        // 41 8B 96 ?? ?? ?? ??   mov edx, [r14+d32]
        Candidate::direct(
            "PartSlotRefresh_P2_PostAllocaThroughCountLoad",
            Pattern::literal(
                "49 8B F1 41 0F B7 D8 0F B7 FA 4C 8B F1 48 8D 8D ?? ?? ?? ?? E8 ?? ?? ?? ?? 90 41 8B 96 ?? ?? ?? ??"
            ),
            -0x2d
        ),

        // P3 - the part-record search loop, which encodes the structure rather than the frame: the index copy, the
        // `lea rcx,[rax+rax*2]` triple-scale and the `lea rcx,[rcx*8]` that completes the 0x18 record stride, then
        // the WORD compare of the record's tag against the wanted one. Survives a prologue reshuffle that sinks both
        // rows above. Stops before the loop's `jz`/`jb`, because a short Jcc flips encoding freely
        // (aob-signatures.md section 9). The scale-index lea carries a disp32 the compiler may fold a record offset
        // into, so the row wildcards it.

        // 41 8B C0                  mov eax, r8d
        // 48 8D 0C 40               lea rcx, [rax+rax*2]
        // 48 8D 0C CD ?? ?? ?? ??   lea rcx, [rcx*8+d32]
        // 66 42 39 3C 09            cmp [rcx+r9], di
        Candidate::direct(
            "PartSlotRefresh_P3_RecordSearchLoop",
            Pattern::literal("41 8B C0 48 8D 0C 40 48 8D 0C CD ?? ?? ?? ?? 66 42 39 3C 09"),
            -0x70
        ),
    };

    /**
     * @brief SlotPopulator - populates the character's slot array with item visual data then calls
     *        VisualEquipChange. This is the function the server equip handler invokes to trigger a full visual equip
     *        with mesh loading.
     *
     * Signature (x64 __fastcall):
     *   __int64 SlotPopulator(
     *       __int64 a1, unsigned __int16* a2_itemData, __int64 a3_swapEntry)
     *
     * a2 is a 16-byte structure:
     *   +0:  uint16 item ID
     *   +2:  byte   flag (2 = normal equip)
     *   +4:  int32  (-1)
     *   +12: uint16 secondary slot (0xFFFF to skip)
     *
     * Entry layout, with the byte lengths that produce the offsets:
     *     +0x00  48 89 5C 24 08              mov [rsp+8],rbx      (rbx is SPILLED here, not pushed)
     *     +0x05  4C 89 44 24 18              mov [rsp+18],r8
     *     +0x0A  55 56 57 41 54 41 55 41 56 41 57
     *     +0x15  48 8B EC                    mov rbp,rsp
     *     +0x18  48 83 EC ??                 sub rsp,imm8
     *     +0x1C  4C 8B E2 4C 8B E9 33 FF     <- P2 anchors here, so -0x1C
     *     +0x24  89 7D ??
     *     +0x27  BE FF FF FF FF              <- P3 anchors here, so -0x27
     *
     * The compiler owns which register holds the -1 sentinel, and an extended register adds a REX prefix to both
     * sentinel instructions. P2 spans both with a bounded gap, so it survives a rotation. P3 pins the register, so
     * re-cut it when the register rotates.
     *
     * @warning A Direct-mode walk-back is exactly as build-specific as the pattern bytes are, and nothing in the
     *          resolver validates it. That is why every walk-back below is spelled out with the byte lengths that
     *          produce it. A prologue that changes length leaves the body bytes a row matches on untouched, so the
     *          row still resolves, to the wrong address. Landing short puts the target inside the PREVIOUS
     *          function's `pop` chain, and calling that corrupts the stack. Re-measure the walk-back whenever the
     *          prologue moves, and treat "the pattern still matches" as saying nothing about whether the offset is
     *          still right. LT inline-hooks this target, so the registry's code_site validator is the runtime
     *          backstop for exactly this.
     */
    inline const Candidate SLOT_POPULATOR_CANDIDATES[] = {
        // P1 - full prologue through the register shuffle (mov r12,rdx; mov r13,rcx; xor edi,edi). The row
        // wildcards the frame immediate. The spill/push split and the `mov rbp,rsp` framing carry the match.

        // 48 89 5C 24 08   mov [rsp+0x8], rbx
        // 4C 89 44 24 18   mov [rsp+0x18], r8
        // 55               push rbp
        // 56               push rsi
        // 57               push rdi
        // 41 54            push r12
        // 41 55            push r13
        // 41 56            push r14
        // 41 57            push r15
        // 48 8B EC         mov rbp, rsp
        // 48 83 EC ??      sub rsp, imm8
        // 4C 8B E2         mov r12, rdx
        // 4C 8B E9         mov r13, rcx
        // 33 FF            xor edi, edi
        Candidate::direct(
            "SlotPopulator_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 08 4C 89 44 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC ?? 4C 8B E2 4C 8B E9 "
                "33 FF"
            )
        ),

        // P2 - post-alloca anchor: register shuffle + the mov-edi-to-stack, then the sentinel store and the 0xFFFF
        // seed. The `[8-10]` gap spans the sentinel load and its 16-bit copy, 8 bytes with a legacy register and 10
        // with an extended one. Offset -0x1C backs up to function start.

        // 4C 8B E2         mov r12, rdx
        // 4C 8B E9         mov r13, rcx
        // 33 FF            xor edi, edi
        // 89 7D ??         mov [rbp-d8], edi
        // [8-10]           mov reg32, -1 ; movzx eax, reg16
        // 66 89 45 ??      mov [rbp+d8], ax
        // BB FF FF 00 00   mov ebx, 0xFFFF
        Candidate::direct(
            "SlotPopulator_P2_PostAlloca",
            Pattern::literal("4C 8B E2 4C 8B E9 33 FF 89 7D ?? [8-10] 66 89 45 ?? BB FF FF 00 00"),
            -0x1c
        ),

        // P3 - deeper anchor on the mov esi,-1 sentinel + the inline mov [rbp+X],ax ; mov ebx,0FFFFh follow-up.
        // Skips the register shuffle entirely and pins the post-init block. The row wildcards the frame slot that
        // receives the sentinel, because the compiler assigns that local. Offset -0x27 backs up to function start.

        // BE FF FF FF FF   mov esi, -1
        // 0F B7 C6         movzx eax, si
        // 66 89 45 ??      mov [rbp+d8], ax
        // BB FF FF 00 00   mov ebx, 0xFFFF
        // 66 39 1A         cmp [rdx], bx
        Candidate::direct(
            "SlotPopulator_P3_SentinelInit",
            Pattern::literal("BE FF FF FF FF 0F B7 C6 66 89 45 ?? BB FF FF 00 00 66 39 1A"),
            -0x27
        ),
    };

    /**
     * @brief StringInfoRegistry global - the StringInfo registry struct.
     *
     * Its count and row array follow the shared pa::StaticInfoManager2 layout (static_info_manager.hpp).
     * prefab_wrapper_swap walks this registry to resolve prefab NAMES to entry wrapper-ptrs.
     *
     * The per-entry layout that each row points at (sentinel, hash, wrapper) does NOT move with the container. Do NOT
     * apply a container change to the LoaderRegistry: it is not a pa::StaticInfoManager2 and keeps its own layout.
     *
     * The backing registry class is pa::StringInfoManager (StaticInfoManager2<...> family). The resolver re-finds the
     * live holder each launch, so no absolute address is recorded here.
     *
     * All three candidates anchor on a `mov reg, [rip+disp32]` that loads this address. Each row wildcards the
     * disp32, and the rest of the 16+ byte window is unique text module-wide.
     *
     * @warning Do NOT anchor a row on a manager-lookup primitive. The engine does not reach a manager through
     *          `mov reg,[rip+holder]; add reg,<subobj>; lea rdx,[frame]; call`. That shape does not exist in the
     *          image, so an `add reg, imm8` row cannot be built here however tempting the idiom looks.
     * @note The engine emits the accessor that replaces it as a byte-identical template clone per manager,
     *       differing in RIP displacement. Any pattern cut from a clone body therefore matches every manager at once
     *       and can never satisfy require_unique. Each row below anchors in a distinct CALLER instead, which is the
     *       only place manager-specific context survives.
     */
    inline const Candidate STRING_INFO_REGISTRY_CANDIDATES[] = {
        // P1 - caller that loads a `+0x828` field and null-checks it before the registry load. That field read is
        // the caller-specific part and carries the whole uniqueness budget. The bucket-probe tail after the load
        // (`cmp dword [reg+live],0` / `mov r8d,[reg+buckets]` / `mov ecx,[rcx+0x18]`) confirms it is a registry access
        // and not an unrelated global. The row wildcards both hash-table displacements, because that table sits behind
        // the shared manager base and moves whenever the base changes size. Both short branches sit in `[2-6]` bounded
        // gaps, so a rel8-to-rel32 widening of either keeps the row alive; the resolver adds the first gap's width
        // before it applies the `|` marker, so the marker still lands on the load.

        // 48 8B BA 28 08 00 00   mov rdi, [rdx+0x828]
        // 48 85 FF               test rdi, rdi
        // [2-6]                  je <rel8 or rel32>
        // 4C 8B 15 ?? ?? ?? ??   mov r10, [rip+d32]   <- result offset
        // 41 83 7A ?? 00         cmp dword [r10+d8], 0x0   ; live-entry count
        // [2-6]                  je <rel8 or rel32>
        // 45 8B 42 ??            mov r8d, [r10+d8]         ; bucket count
        // 8B 49 18               mov ecx, [rcx+0x18]
        Candidate::rip_relative(
            "StringInfoRegistry_P1_Field828GuardedLoad",
            Pattern::literal(
                "48 8B BA 28 08 00 00 48 85 FF [2-6] | 4C 8B 15 ?? ?? ?? ?? 41 83 7A ?? 00 [2-6] 45 8B 42 ?? 8B 49 18"
            ),
            3,
            7
        ),

        // P2 - interleaved call site. The compiler schedules a `mov [rdi+0xD8],cx` field store around the registry
        // load, so this window is built entirely from game-owned displacements: the two struct fields (0xD8, 0xDC) and
        // the source field (+0x38) carry the whole uniqueness budget. The row wildcards the load destination and the
        // source base register, which are compiler-owned. The field-store base is compiler-owned too and has to be
        // re-cut when it moves.

        // 48 8B ?? ?? ?? ?? ??   mov reg, [rip+d32]
        // 45 33 C0               xor r8d, r8d
        // 0F B7 08               movzx ecx, word [rax]
        // 66 89 8F D8 00 00 00   mov [rdi+0xD8], cx
        // 8B ?? 38               mov eax, [reg+0x38]
        // 89 87 DC 00 00 00      mov [rdi+0xDC], eax
        Candidate::rip_relative(
            "StringInfoRegistry_P2_InterleavedFieldStore",
            Pattern::literal("48 8B ?? ?? ?? ?? ?? 45 33 C0 0F B7 08 66 89 8F D8 00 00 00 8B ?? 38 89 87 DC 00 00 00"),
            3,
            7
        ),

        // P3 - a third call site, in a caller neither P1 nor P2 touches, so a rewrite of one caller cannot take the
        // whole cascade down. Shape: load a name-hash field, branch out when it is zero, then load the registry and run
        // the same bucket probe. Every branch sits in a `[2-6]` bounded gap, so a rel8 and a rel32 form both match. The
        // row wildcards both hash-table displacements for the reason P1 states.

        // 41 8B 4C 24 74         mov ecx, [r12+0x74]
        // 85 C9                  test ecx, ecx
        // [2-6]                  je <rel32 or rel8>
        // 4C 8B 1D ?? ?? ?? ??   mov r11, [rip+d32]        <- result offset
        // 41 83 7B ?? 00         cmp dword [r11+d8], 0x0   ; live-entry count
        // [2-6]                  je <rel8 or rel32>
        // 45 8B 43 ??            mov r8d, [r11+d8]         ; bucket count
        // 45 85 C0               test r8d, r8d
        Candidate::rip_relative(
            "StringInfoRegistry_P3_HashFieldGuardedLoad",
            Pattern::literal(
                "41 8B 4C 24 74 85 C9 [2-6] | 4C 8B 1D ?? ?? ?? ?? 41 83 7B ?? 00 [2-6] 45 8B 43 ?? 45 85 C0"
            ),
            3,
            7
        ),
    };

    /**
     * @brief StringInfoVtable sentinel, resolved at runtime.
     * @details No hardcoded address. An absolute vtable value goes stale on every game build.
     *
     * Vtable pointer used as the +0x08 sentinel of every StringInfo entry. prefab_wrapper_swap reads it to filter out
     * non-StringInfo heap rows during walk_string_info.
     *
     * The engine references this vtable from many thousands of sites, most of them bulk static-initializer tables
     * that carry no context at all, so a row must carry enough caller-specific context to stay unique. Every row
     * wildcards the RIP displacement and keeps only opcodes, ModRM bytes and game-owned field offsets.
     *
     * All three rows anchor on the same semantic event, an entry constructor writing this vtable into the entry's
     * `+0x08` slot, but in three unrelated functions, so no single recompile takes the cascade down. The `+0x08`
     * store is the load-bearing part. It is the field the walk_string_info filter later reads, so a row that matches
     * proves the value is the entry sentinel and not some other constant.
     *
     * @warning Do not shorten these rows toward the bare `lea`. The surrounding stores are the only thing separating
     *          a real ctor from the static-initializer noise.
     */
    inline const Candidate STRING_INFO_VTABLE_CANDIDATES[] = {
        // P1 - ctor that zeroes its header first: `xor r15d,r15d ; mov [rbp+8],r15 ; lea r?,[rip+vtable] ;
        // mov [rbp+8],r12 ; mov [rbp+0x10],r15d ; mov [rbp+0x18],r15 ; mov byte [rbp+0x20],0xFF`. The trailing
        // 0xFF byte-store is the entry's "unset" marker and is what makes the window unique.

        // 45 33 FF               xor r15d, r15d
        // 4C 89 7D 08            mov [rbp+0x8], r15
        // 4C 8D ?? ?? ?? ?? ??   lea reg, [rip+d32]
        // 4C 89 65 08            mov [rbp+0x8], r12
        // 44 89 7D 10            mov [rbp+0x10], r15d
        // 4C 89 7D 18            mov [rbp+0x18], r15
        // C6 45 20 FF            mov byte [rbp+0x20], -0x1
        Candidate::rip_relative(
            "StringInfoVtable_P1_ZeroedHeaderCtor",
            Pattern::literal(
                "45 33 FF 4C 89 7D 08 4C 8D ?? ?? ?? ?? ?? 4C 89 65 08 44 89 7D 10 4C 89 7D 18 C6 45 20 FF"
            ),
            10,
            14
        ),

        // P2 - allocate-then-construct site: the indirect allocator call, the two-arm join, then the vtable store
        // into the fresh entry and the `mov rax,[rdi+0x18]` / `mov [rax+r13*8],rbx` publish into the owning vector
        // plus its `inc dword [rdi+4]` count bump.

        // 48 8B 08               mov rcx, [rax]
        // FF 15 ?? ?? ?? ??      call qword [rip+d32]
        // EB 07                  jmp +0x7
        // 4C 8D ?? ?? ?? ?? ??   lea reg, [rip+d32]   <- result offset
        // 4C 89 73 08            mov [rbx+0x8], r14
        // 48 8B 47 18            mov rax, [rdi+0x18]
        // 4A 89 1C E8            mov [rax+r13*8], rbx
        // FF 47 04               inc [rdi+0x4]
        Candidate::rip_relative(
            "StringInfoVtable_P2_AllocCtorPublish",
            Pattern::literal(
                "48 8B 08 FF 15 ?? ?? ?? ?? EB 07 | 4C 8D ?? ?? ?? ?? ?? 4C 89 73 08 48 8B 47 18 4A 89 1C E8 FF 47 04"
            ),
            3,
            7
        ),

        // P3 - a third ctor sharing P2's allocator lead-in but a different tail: the vtable store is followed by a
        // `mov byte [obj+0x10],1` flag write and a `mov [obj+0x18],reg` back-reference. That tail is what separates
        // it from P2, and the two rows are in different functions. The object's base register and the two stored
        // registers are compiler-owned and wildcarded. The field displacements and the flag value carry the shape.

        // 48 8B 08               mov rcx, [rax]
        // FF 15 ?? ?? ?? ??      call qword [rip+d32]
        // EB 07                  jmp +0x7
        // 4C 8D ?? ?? ?? ?? ??   lea reg, [rip+d32]   <- result offset
        // 4C 89 ?? 08            mov [rsi+0x8], r14
        // C6 ?? 10 01            mov byte [rsi+0x10], 0x1
        // 4? 89 ?? 18            mov [rsi+0x18], r12
        Candidate::rip_relative(
            "StringInfoVtable_P3_FlaggedCtor",
            Pattern::literal(
                "48 8B 08 FF 15 ?? ?? ?? ?? EB 07 | 4C 8D ?? ?? ?? ?? ?? 4C 89 ?? 08 C6 ?? 10 01 4? 89 ?? 18"
            ),
            3,
            7
        ),
    };

    /**
     * @brief LoaderRegistry singleton - the engine partprefab name->wrapper registry.
     *
     * The engine's own name lookup dereferences this singleton and queries [+0x50]. prefab_wrapper_swap reads it on
     * init to enumerate prefab wrappers, and indexes that walk instead of calling the engine primitive.
     *
     * Layout both consumers depend on: the slot dereferences to the registry struct, whose table struct sits at +0x50
     * with its u32 entry count at +0x04 and its flat qword entry-pointer array at +0x18. This registry is NOT a
     * pa::StaticInfoManager2, so a change to that base leaves it alone.
     *
     * IteminfoHolder and StringinfoHolder reach their slots without a cascade of their own:
     *
     *   StringinfoHolder - never a distinct global. It is the same slot as StringInfoRegistry, so itemmesh_dumper
     *                      resolves it through STRING_INFO_REGISTRY_CANDIDATES above.
     *
     *   IteminfoHolder   - resolved by ItemNameTable's bounded call-graph walk, which reaches the correct clone
     *                      first and only then reads its displacement. Read it via
     *                      ItemNameTable::instance().iteminfo_holder_addr().
     *
     * @warning IteminfoHolder and StringinfoHolder deliberately have NO AOB cascade. Do not add one. The per-manager
     *          lookups are byte-identical template instances that take their manager in rcx, so they name no global
     *          at all, and every caller loads its manager with the same `mov rcx,[rip+disp32] ; call` pair. Any window
     *          cut from such a call site matches every manager in the image at once and can never satisfy
     *          require_unique. Only the call graph tells the iteminfo call site apart.
     * @warning The adjacent +0x50 slot still holds a valid-looking heap pointer into a DIFFERENT array, so a stale
     *          displacement reads the wrong array instead of faulting. The failure is SILENT.
     */
    inline const Candidate LOADER_REGISTRY_CANDIDATES[] = {
        // WARNING for P1. The add-0xD0 window is SHARED: two sites in the module carry it, and only one of them
        // loads THIS registry. The other is a decoy on a different global, separated only by what follows the add -
        // the decoy calls immediately, this site passes an argument first. Keep whatever instruction sits between
        // the add and the call inside the window. Without it the row is a coin flip between two globals, and both
        // outcomes resolve cleanly, so nothing downstream will tell you which one you got.
        //
        // That argument instruction is also the volatile part of the window: it is a one-instruction argument setup
        // whose form the compiler is free to change. Wildcard its operand, never its position.
        //
        // This registry's container field (the compare in P3) and the sibling pa::StaticInfoManager2 family (see
        // STRING_INFO_REGISTRY_CANDIDATES) move in OPPOSITE directions across builds. Never blanket-apply a layout
        // shift from one registry to another.

        // P1 - distinctive 64-bit add-immediate `48 81 C1 D0 00 00 00` (add rcx, 0xD0) after the registry load.
        // That is a stable game-struct walk offset. See the decoy warning above for why the window runs past it.

        // 48 8B 0D ?? ?? ?? ??   mov rcx, [rip+d32]
        // 48 81 C1 D0 00 00 00   add rcx, 0xD0
        // 48 8B ??               mov reg, reg
        // E8 ?? ?? ?? ??         call <rel32>
        // 48 85 C0               test rax, rax
        // 0F 85                  jne <rel32>
        Candidate::rip_relative(
            "LoaderRegistry_P1_AddD0CallSite",
            Pattern::literal("48 8B 0D ?? ?? ?? ?? 48 81 C1 D0 00 00 00 48 8B ?? E8 ?? ?? ?? ?? 48 85 C0 0F 85"),
            3,
            7
        ),

        // P2 - load the registry, walk `+0x70`, then read the count at `+0x04` of that sub-object. The load's
        // destination register is compiler-owned, and the two instructions after it name the same register, so the
        // trio moves as a unit and there is nothing useful to wildcard: pin it and let the row fail loudly into P3
        // if it rotates.

        // 4C 8B 3D ?? ?? ?? ??   mov r15, [rip+d32]
        // 49 83 C7 70            add r15, 0x70
        // 45 8B 67 04            mov r12d, [r15+0x4]
        Candidate::rip_relative(
            "LoaderRegistry_P2_RegistryWalkToCount",
            Pattern::literal("4C 8B 3D ?? ?? ?? ?? 49 83 C7 70 45 8B 67 04"),
            3,
            7
        ),

        // P3 - a STORE (`mov [rip+disp32], rbx`) that initializes the singleton at engine-init time, not a load. The
        // disp32 still resolves to the singleton address. Distinctive context: the container-field compare right
        // after it.
        //
        // The row wildcards the container field displacement down to its low two bytes. That field tracks the
        // container's layout and moves on its own while every other byte in the window stays put, so a pinned form
        // silently matches nothing. The `04 00` high half stays literal: a displacement in the 0x0004xxxx range is
        // what keeps the compare distinguishable from an ordinary small-offset one.
        //
        // Some builds route the container pointer through an inline `EB 03` short jump and a `mov r64,r64` before
        // the compare, others compare against the incoming register directly, so a `[0-5]` gap spans that optional
        // pair. The compare's base register is compiler-assigned, so its ModRM keeps only the `9?` nibble.

        // 48 89 03               mov [rbx], rax
        // 48 89 1D ?? ?? ?? ??   mov [rip+d32], rbx
        // [0-5]                  jmp +0x3 ; mov reg, reg (when present)
        // 48 3B 9? ?? ?? 04 00   cmp rbx, [reg+d32]
        Candidate::rip_relative(
            "LoaderRegistry_P3_InitStoreSite",
            Pattern::literal("48 89 03 48 89 1D ?? ?? ?? ?? [0-5] 48 3B 9? ?? ?? 04 00"),
            6,
            10
        ),
    };

    /**
     * @brief NaturalPipeline - engine unlink function.
     *
     * prefab_wrapper_swap installs a MidHook here to substitute Kliff src wrappers with target wrappers in the engine's
     * unlink list (helm/cloak ghost cleanup).
     *
     * The function is a 6k-byte unlink pipeline that pushes all 8 callee-saved registers, so the prologue is highly
     * distinctive.
     */
    inline const Candidate NATURAL_PIPELINE_CANDIDATES[] = {
        // P1 - full prologue + chkstk preamble + post-alloca arg shuffle. The stack reservation size changes across
        // patches, which sinks any row that pins the chkstk B8 immediate or the lea displacement. Both are therefore
        // wildcarded, and the frame-independent body shuffle (a3 and a2 and a1 parked in callee-saved registers,
        // then `cmp [a3+8]`) carries the uniqueness.
        //
        // P2 wildcards the last two shuffle moves down to their opcode, and P3 wildcards all three. Each is a
        // 3-byte reg-to-reg `mov`, so the window length is fixed either way, while WHICH register each one lands in
        // is exactly what register allocation drifts - one changed byte there is enough to retire every row that
        // pins it. The `48 2B E0` chkstk adjustment ahead of the shuffle and the `41 83 78 08 00` argument test
        // behind it are what carry the match.
        //
        // The fourth argument is a bool, and its home store flips between a qword `mov [rsp+0x20],r9` (`4C 89`) and a
        // byte `mov [rsp+0x20],r9b` (`44 88`) across builds. Both rows nibble-wildcard those two bytes and pin the
        // `4C 24 20` ModRM/SIB/disp tail they share.

        // 48 89 5C 24 10            mov [rsp+0x10], rbx
        // 4? 8? 4C 24 20            mov [rsp+0x20], r9b
        // 4C 89 44 24 18            mov [rsp+0x18], r8
        // 48 89 4C 24 08            mov [rsp+0x8], rcx
        // 55                        push rbp
        // 56                        push rsi
        // 57                        push rdi
        // 41 54                     push r12
        // 41 55                     push r13
        // 41 56                     push r14
        // 41 57                     push r15
        // 48 8D AC 24 ?? ?? FF FF   lea rbp, [rsp-d32]
        // B8 ?? ?? 00 00            mov eax, imm32
        // E8 ?? ?? ?? ??            call <rel32>
        // 48 2B E0                  sub rsp, rax
        // 4D 8B E8                  mov r13, r8
        // ?? 8B ??                  mov reg, arg2
        // ?? 8B ??                  mov reg, arg1
        // 41 83 78                  cmp dword [r8+d8], imm8 (truncated)
        Candidate::direct(
            "NaturalPipeline_P1_FullPrologueChkstk",
            Pattern::literal(
                "48 89 5C 24 10 4? 8? 4C 24 20 4C 89 44 24 18 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 "
                "48 8D AC 24 ?? ?? FF FF B8 ?? ?? 00 00 E8 ?? ?? ?? ?? 48 2B E0 4D 8B E8 ?? 8B ?? ?? 8B ?? 41 83 78"
            )
        ),

        // P2 - post-arg-spill prologue. anchors past the first arg-home store onto the (wildcarded) lea rbp + chkstk
        // pair and the body shuffle. Walk-back -5 = past `48 89 5C 24 10` to start.

        // 4? 8? 4C 24 20            mov [rsp+0x20], r9b
        // 4C 89 44 24 18            mov [rsp+0x18], r8
        // 48 89 4C 24 08            mov [rsp+0x8], rcx
        // 55                        push rbp
        // 56                        push rsi
        // 57                        push rdi
        // 41 54                     push r12
        // 41 55                     push r13
        // 41 56                     push r14
        // 41 57                     push r15
        // 48 8D AC 24 ?? ?? FF FF   lea rbp, [rsp-d32]
        // B8 ?? ?? 00 00            mov eax, imm32
        // E8 ?? ?? ?? ??            call <rel32>
        // 48 2B E0                  sub rsp, rax
        // 4D 8B E8                  mov r13, r8
        // ?? 8B ??                  mov reg, arg2
        // ?? 8B ??                  mov reg, arg1
        // 41 83 78                  cmp dword [r8+d8], imm8 (truncated)
        Candidate::direct(
            "NaturalPipeline_P2_PostArgSpill",
            Pattern::literal(
                "4? 8? 4C 24 20 4C 89 44 24 18 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? FF FF "
                "B8 ?? ?? 00 00 E8 ?? ?? ?? ?? 48 2B E0 4D 8B E8 ?? 8B ?? ?? 8B ?? 41 83 78"
            ),
            -5
        ),

        // P3 - chkstk size (wildcarded) + stack adjustment + arg-shuffle. The 48 2B E0 (sub rsp, rax) is the
        // conventional __chkstk post-call. Walk-back -0x27 to function start.

        // B8 ?? ?? 00 00   mov eax, imm32
        // E8 ?? ?? ?? ??   call <rel32>
        // 48 2B E0         sub rsp, rax
        // ?? 8B ??         mov reg, arg3
        // ?? 8B ??         mov reg, arg2
        // ?? 8B ??         mov reg, arg1
        // 41 83 78 08 00   cmp dword [r8+0x8], 0x0
        Candidate::direct(
            "NaturalPipeline_P3_PostChkstkArgShuffle",
            Pattern::literal("B8 ?? ?? 00 00 E8 ?? ?? ?? ?? 48 2B E0 ?? 8B ?? ?? 8B ?? ?? 8B ?? 41 83 78 08 00"),
            -0x27
        ),
    };

    // prefab_wrapper_swap module function targets.
    //
    // Each carries its own cascade, ordered most-specific-first per
    // CrimsonDesertCore/external/DetourModKit/docs/misc/aob-signatures.md.
    //
    //   PartListMerge    : part-list assembly. Hooked to learn which actor the following struct-copies belong to.
    //   UnlinkByWrapper  : unlink one wrapper from a body. Called direct.
    //   PartDescriptorBuild : per-socket descriptor build. Hooked by socket_mesh_override to rewrite the mesh.
    //   StructCopy       : 0x40-byte struct-copy hot path, inline-hooked to swap source wrapper-ptrs.
    //
    // Verify every row's hit count against the live module before you ship a change. Where a function has a sibling
    // clone (a linker-emitted duplicate compiled from a templated header) and no global anchor is unique, the
    // cascade leads with a RipRelative call-site anchor. That anchor walks an `E8 disp32` from a known caller, which
    // IS unique, to the canonical target.

    /**
     * @brief Part-list assembly function - merges an actor's part lists into its render container.
     *
     * Signature `f(a1 = assembly node, a2 = container, a3 = destination container)`.
     *
     * LT hooks this purely to learn WHICH actor the following struct-copy calls belong to. The node at `a1` carries
     * its appearance asset path at `+0x18` (a StringInfo wrapper), which
     * `CDCore::classify_appearance_by_path` maps to a protagonist index. The struct-copy chokepoint itself receives
     * only a staging-vector slot as its first argument, so it has no actor identity of its own.
     *
     * Each row wildcards the `lea rbp, [rsp-disp32]` frame size, the chkstk immediate and its call displacement, so
     * a frame-size change does not invalidate the anchor.
     */
    inline const Candidate PART_LIST_MERGE_CANDIDATES[] = {
        // P1 - prologue through the argument shuffle and into the three-way count sum. The register-save block
        // ALONE is not unique (the push-run plus large-frame-lea shape matches double digits of functions
        // module-wide), so the pattern deliberately runs on through chkstk into the shuffle and the count reads,
        // which is what makes it a single hit.
        //
        // Whether a given callee-saved register is pushed or spilled to its home slot is compiler-owned, and so is
        // which register each shuffle move lands in. The row wildcards the three moves to their opcode for the same
        // reason as NaturalPipeline: they are fixed-length reg-to-reg moves, so wildcarding costs no window length,
        // and the `8B 51 60 03 51 48` count sum behind them is what carries the match.

        // 48 89 54 24 10            mov [rsp+0x10], rdx
        // 55                        push rbp
        // 53                        push rbx
        // 56                        push rsi
        // 57                        push rdi
        // 41 54                     push r12
        // 41 55                     push r13
        // 41 56                     push r14
        // 41 57                     push r15
        // 48 8D AC 24 ?? ?? ?? ??   lea rbp, [rsp-d32]
        // B8 ?? ?? ?? ??            mov eax, imm32
        // E8 ?? ?? ?? ??            call <rel32>
        // 48 2B E0                  sub rsp, rax
        // ?? 8B ??                  mov reg, arg3
        // ?? 8B ??                  mov reg, arg2
        // ?? 8B ??                  mov reg, arg1
        // 8B 51 60                  mov edx, [rcx+0x60]
        // 03 51 48                  add edx, [rcx+0x48]
        Candidate::direct(
            "PartListMerge_P1_PrologueThroughArgShuffle",
            Pattern::literal(
                "48 89 54 24 10 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? B8 ?? ?? ?? ?? "
                "E8 ?? ?? ?? ?? 48 2B E0 ?? 8B ?? ?? 8B ?? ?? 8B ?? 8B 51 60 03 51 48"
            )
        ),

        // P2 - argument shuffle plus the three-way count sum that sizes the destination reserve
        // (`list2count + list1count + a2count`). Unique on its own and independent of the prologue, so it survives a
        // register-save reshuffle that P1 misses. It matches INSIDE the function, so disp_offset walks back to the
        // entry. Re-measure that delta on patch day. The caller's prologue check catches a drifted delta.

        // ?? 8B ??      mov reg, arg3
        // ?? 8B ??      mov reg, arg2
        // ?? 8B ??      mov reg, arg1
        // 8B 51 60      mov edx, [rcx+0x60]
        // 03 51 48      add edx, [rcx+0x48]
        // 41 03 ?? 08   add reg, [reg+0x8]
        // 41 39 50 0C   cmp [r8+0xC], edx
        Candidate::direct(
            "PartListMerge_P2_ArgShuffleCountSum",
            Pattern::literal("?? 8B ?? ?? 8B ?? ?? 8B ?? 8B 51 60 03 51 48 41 03 ?? 08 41 39 50 0C"),
            -0x26
        ),
    };

    /**
     * @brief UnlinkByWrapper - direct unlink-a-single-wrapper-from-a-body primitive.
     *
     * Signature `__int64 __fastcall(parent, _QWORD **wrapper, a3, a4)`. **`a3` / `a4` are optional out-vectors and
     * are safe to pass 0.** Returns the number of records unlinked.
     *
     * Walks the body's attached-record vector (`parent+0x58` data, `parent+0x60` count, each entry's `+0x08`
     * leading to a record whose `+0x40` holds the identity wrapper), exact-matches against `**a2`, and swap-and-pop
     * unlinks every match.
     *
     * NaturalPipeline calls this per input wrapper after its router step. Calling it DIRECTLY is what lets LT evict a
     * specific stale visual without a synthesized NaturalPipeline call (which needs two simultaneously-valid
     * input lists) and without driving `SafeTearDown`.
     */
    inline const Candidate UNLINK_BY_WRAPPER_CANDIDATES[] = {
        // P1 - prologue through the argument shuffle. The two argument spills (`rbx` to `rsp+0x10`, `r9` to
        // `rsp+0x20`) plus the 7 pushes and the `mov r15,r8 / mov rdi,rdx` tail make this a single hit. Verified
        // count == 1 against the live image. The bare prologue alone is NOT unique in this binary.

        // 48 89 5C 24 10   mov [rsp+0x10], rbx
        // 4C 89 4C 24 20   mov [rsp+0x20], r9
        // 55               push rbp
        // 56               push rsi
        // 57               push rdi
        // 41 54            push r12
        // 41 55            push r13
        // 41 56            push r14
        // 41 57            push r15
        // 48 83 EC 70      sub rsp, 0x70
        // 4D 8B F8         mov r15, r8
        // 48 8B FA         mov rdi, rdx
        Candidate::direct(
            "UnlinkByWrapper_P1_PrologueThroughArgShuffle",
            Pattern::literal(
                "48 89 5C 24 10 4C 89 4C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 70 4D 8B F8 48 8B FA"
            )
        ),

        // P2 - the record-vector scan head, which encodes the structure rather than the frame: load `a1+0x58`, load
        // `a1+0x60`, scale by 16, form the end pointer, and bail when empty. Survives a prologue reshuffle. Matches
        // INSIDE the function, so disp_offset walks back to the entry. Re-measure that delta on patch day, and note
        // the caller's prologue check is what catches it when it drifts.

        // 4C 8B 51 58   mov r10, [rcx+0x58]
        // 44 8B 59 60   mov r11d, [rcx+0x60]
        // 49 C1 E3 04   shl r11, 0x4
        // 4D 03 DA      add r11, r10
        Candidate::direct(
            "UnlinkByWrapper_P2_RecordVectorScanHead",
            Pattern::literal("4C 8B 51 58 44 8B 59 60 49 C1 E3 04 4D 03 DA"),
            -0x22
        ),
    };

    /**
     * @brief PartDescriptorBuild - builds the part descriptor for ONE socket and appends it to the rebuild request.
     *
     * Signature `f(a1, int16_t *part_id, uint16_t slot_tag, uint32_t *a4, char a5, int64_t record, uint64_t
     * *out_list)`. The first four arrive in registers and the last three on the stack. The body reads them back at
     * rbp+0x230, rbp+0x238 and rbp+0x240. It expands the part to mesh ids, and for each one takes the canonical wrapper
     * (interned wrapper + 0x18) into the descriptor's FIRST field before appending the 112-byte descriptor to
     * `out_list`.
     *
     * That first field is the mesh that will be attached to the socket, which makes this the override point: the
     * slot tag is an argument here, whereas the append itself (already hooked as StructCopy) cannot tell which
     * socket it is serving.
     */
    inline const Candidate PART_DESCRIPTOR_BUILD_CANDIDATES[] = {
        // P1 - the full prologue: the `mov rax,rsp` frame plus four argument spills, eight pushes, and the frame
        // setup pair that follows. The pushes alone are NOT enough. That shorter window also matches an unrelated
        // function, so the row has to reach the `lea rbp,[rax-disp32]` / `sub rsp,imm32` pair to be singular. The
        // row wildcards both displacements, because the compiler sizes the frame. Match lands on the function start.

        // 48 8B C4               mov rax, rsp
        // 4C 89 48 20            mov [rax+0x20], r9
        // 66 44 89 40 18         mov [rax+0x18], r8w
        // 48 89 50 10            mov [rax+0x10], rdx
        // 48 89 48 08            mov [rax+0x8], rcx
        // 55                     push rbp
        // 53                     push rbx
        // 56                     push rsi
        // 57                     push rdi
        // 41 54                  push r12
        // 41 55                  push r13
        // 41 56                  push r14
        // 41 57                  push r15
        // 48 8D A8 ?? ?? ?? ??   lea rbp, [rax-d32]
        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        Candidate::direct(
            "PartDescriptorBuild_P1_FullPrologue",
            Pattern::literal(
                "48 8B C4 4C 89 48 20 66 44 89 40 18 48 89 50 10 48 89 48 08 55 53 56 57 41 54 41 55 41 56 41 57 "
                "48 8D A8 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ??"
            )
        ),

        // P2 - post-frame argument shuffle plus the item-id sentinel test. anchors past the prologue and past the
        // xmm spills entirely, so a spill reorder or a frame resize that sinks P1 leaves this row standing. Shape:
        // the four argument moves (r9 -> rbx, r8w -> the slot-tag register, rdx -> the part_id register, rcx -> the
        // context register), the zeroed loop counter and its two frame spills, then `mov eax,0FFFFh` and the WORD
        // compare against `*part_id` that decides whether there is anything to build. The row wildcards both frame
        // displacements, and the REX nibble and ModRM of the slot-tag and part_id moves, whose destination registers
        // the compiler reassigns between builds. The 0xFFFF sentinel is semantic and stays literal.
        //
        // The walk-back to the function start spans the xmm spill block, whose width is a compiler choice, so it is
        // as build-specific as the pattern itself. Re-measure it on every patch, do not carry it forward.

        // 49 8B D9         mov rbx, r9
        // 4? 0F B7 ??      movzx esi, r8w
        // 4? 8B ??         mov r13, rdx
        // 4C 8B F1         mov r14, rcx
        // 33 FF            xor edi, edi
        // 8B C7            mov eax, edi
        // 89 44 24 ??      mov [rsp+d8], eax
        // 89 44 24 ??      mov [rsp+d8], eax
        // B8 FF FF 00 00   mov eax, 0xFFFF
        // 66 39 02         cmp [rdx], ax
        Candidate::direct(
            "PartDescriptorBuild_P2_ArgShuffleSentinelTest",
            Pattern::literal(
                "49 8B D9 4? 0F B7 ?? 4? 8B ?? 4C 8B F1 33 FF 8B C7 89 44 24 ?? 89 44 24 ?? B8 FF FF 00 00 66 39 02"
            ),
            -0x3d
        ),

        // P3 - the sentinel test and the early-out branch, then the two zeroed out-slot spills and the iteminfo lookup
        // the build opens with. It shares only the sentinel bytes with P2 and nothing at all with P1, and it is
        // downstream of the whole argument shuffle, so a register reallocation across that shuffle - the part of this
        // function that moves most readily - cannot take it down. The row wildcards both frame displacements, the
        // manager global and the call target. The early-out is a `[2-6]` gap because the compiler owns its width. The
        // second spill uses an rsp-relative (`48 89 7C 24 ??`) or an rbp-relative (`48 89 7D ??`) slot, so it keeps its
        // `7?` ModRM nibble, and one `[4-5]` gap spans its SIB and displacement plus the 3-byte `movzx edx,word [rdx]`
        // id read. The lookup takes the manager in rcx, so its global load sits between the id read and the call.
        // Walk back 0x56 to the function start.

        // B8 FF FF 00 00         mov eax, 0xFFFF
        // 66 39 02               cmp [rdx], ax
        // [2-6]                  je <rel8 or rel32>
        // 48 89 7C 24 ??         mov [rsp+d8], rdi
        // 48 89 7?               mov [rbp-d8], rdi (ModRM)
        // [4-5]                  its displacement, then movzx edx, word [rdx]
        // 48 8B 0D ?? ?? ?? ??   mov rcx, [rip+d32]
        // E8                     call <rel32>
        Candidate::direct(
            "PartDescriptorBuild_P3_SentinelToNameLookup",
            Pattern::literal("B8 FF FF 00 00 66 39 02 [2-6] 48 89 7C 24 ?? 48 89 7? [4-5] 48 8B 0D ?? ?? ?? ?? E8"),
            -0x56
        ),
    };

    /**
     * @brief FrameUpdate - the per-frame update step of the game's main loop.
     *
     * The main-loop body calls it once per frame on the main thread, ahead of that frame's scene-graph work (the
     * appearance assembly and its claim-vector walks run deeper in the same step). Two loop bodies carry the call, so
     * the hook fires in both loop modes. game_thread hooks its ENTRY with a mid-hook and drains a one-slot mailbox
     * there, which is how the apply worker gets its engine calls (SlotPopulator, SafeTearDown, the prefab-swap unlink)
     * executed on the thread the engine mutates its scene graph from. See game_thread.hpp for why the thread matters.
     *
     * Shape: a `mov rax,rsp` frame-pointer prologue, spills of rbx and rcx into the caller's home slots, a
     * seven-register push run, `lea rbp,[rax-disp32]`, a disp32 stack frame, five AVX callee-save spills (xmm6-xmm10),
     * then three argument captures into xmm9/xmm10/xmm6, `mov rsi,rcx` and `xor r14d,r14d`. The body walks
     * `[rcx+0x60] -> +0x1080` and calls into it, passes 4 to a second callee, and bumps a frame counter
     * (`inc dword [rax]`) reached through a `[rsi+disp32]` field.
     *
     * Register selectors the allocator can renumber are per-nibble wildcards: the VEX byte's R and vvvv bits (`?8`
     * keeps L and pp) and the REX byte of every GPR move (`4?` keeps the prefix class). The ModRM bytes stay, because
     * their rm fields name ABI-fixed sources (rcx for `this`, xmm1-xmm3 for the arguments).
     *
     * @warning Every row carries the AVX register-capture triple (`vmovaps xmm9,xmm3 / xmm10,xmm2 / xmm6,xmm1`) or the
     *          `[rcx+0x60] -> +0x1080` walk. Those are this function's identity.
     *          The capture triple alone is unique module-wide, and a row built from the prologue alone (mov rax,rsp;
     *          spills; pushes; lea rbp; sub rsp) matches dozens of large frame functions.
     * @warning This anchor gates a hook that RUNS ENGINE CALLS: a wrong match would execute the apply inside an
     *          unrelated function on an unknown thread. function_entry_site guards every row, the FrameUpdateXref
     *          witness (see FRAME_UPDATE_HUD_FORMAT) corroborates the value, and game_thread logs the thread its
     *          first job ran on.
     */
    inline const Candidate FRAME_UPDATE_CANDIDATES[] = {
        // P1 - full prologue through the argument captures. Wildcards the frame displacements (lea rbp, sub rsp), each
        // AVX spill's register bits and stack offset, and the REX bytes of the two GPR moves. Zero walk-back: the
        // match IS the entry.

        // 48 8B C4                  mov rax, rsp
        // 48 89 58 18               mov [rax+0x18], rbx
        // 48 89 48 08               mov [rax+0x08], rcx
        // 55                        push rbp
        // 56                        push rsi
        // 57                        push rdi
        // 41 54                     push r12
        // 41 55                     push r13
        // 41 56                     push r14
        // 41 57                     push r15
        // 48 8D A8 ?? ?? FF FF      lea rbp, [rax-disp32]
        // 48 81 EC ?? ?? 00 00      sub rsp, imm32
        // C5 ?8 29 ?? ??            vmovaps [rax-d8], xmm6
        // C5 ?8 29 ?? ??            vmovaps [rax-d8], xmm7
        // C5 ?8 29 ?? ??            vmovaps [rax-d8], xmm8
        // C5 ?8 29 ?? ??            vmovaps [rax-d8], xmm9
        // C5 ?8 29 ?? ?? ?? ?? ??   vmovaps [rax-disp32], xmm10
        // C5 ?8 28 CB               vmovaps xmm9, xmm3
        // C5 ?8 28 D2               vmovaps xmm10, xmm2
        // C5 ?8 28 F1               vmovaps xmm6, xmm1
        // 4? 8B F1                  mov rsi, rcx
        // 4? 33 F6                  xor r14d, r14d
        Candidate::direct(
            "FrameUpdate_P1_FullPrologue",
            Pattern::literal(
                "48 8B C4 48 89 58 18 48 89 48 08 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 ?? ?? FF FF "
                "48 81 EC ?? ?? 00 00 C5 ?8 29 ?? ?? C5 ?8 29 ?? ?? C5 ?8 29 ?? ?? C5 ?8 29 ?? ?? "
                "C5 ?8 29 ?? ?? ?? ?? ?? C5 ?8 28 CB C5 ?8 28 D2 C5 ?8 28 F1 4? 8B F1 4? 33 F6"
            )
        ),

        // P2 - entry and push run, then ONE bounded gap over the frame setup and the callee-save spills, closed by the
        // register-capture triple. The gap absorbs a frame that shrinks to disp8 forms (lea/sub 4 bytes each, spills 5
        // bytes each) or grows by an extra xmm spill, so a stack-layout change alone cannot retire the row. `[24-64]`
        // holds four to six spills in either displacement width plus the two frame instructions. Zero walk-back: the
        // match IS the entry.

        // 48 8B C4                  mov rax, rsp
        // 48 89 58 18               mov [rax+0x18], rbx
        // 48 89 48 08               mov [rax+0x08], rcx
        // 55 56 57                  push rbp / push rsi / push rdi
        // 41 54 41 55 41 56 41 57   push r12 / push r13 / push r14 / push r15
        // [24-64]                   lea rbp,[rax-disp] ; sub rsp,imm ; vmovaps spills of xmm6..xmm10
        // C5 ?8 28 CB               vmovaps xmm9, xmm3
        // C5 ?8 28 D2               vmovaps xmm10, xmm2
        // C5 ?8 28 F1               vmovaps xmm6, xmm1
        // 4? 8B F1                  mov rsi, rcx
        // 4? 33 F6                  xor r14d, r14d
        Candidate::direct(
            "FrameUpdate_P2_GapTolerantPrologue",
            Pattern::literal(
                "48 8B C4 48 89 58 18 48 89 48 08 55 56 57 41 54 41 55 41 56 41 57 [24-64] "
                "C5 ?8 28 CB C5 ?8 28 D2 C5 ?8 28 F1 4? 8B F1 4? 33 F6"
            )
        ),

        // No call-site row: a RipRelative candidate decode-verifies a RIP-relative MEMORY disp32, and the rel32 of an
        // `E8` call is an immediate, so a row resolved through the call's target can never resolve. A caller-context
        // route has to go through scan() plus resolve_rip_relative() at the call site instead.

        // P3 - first body block, past every prologue byte. The `[rcx+0x60] -> +0x1080` subsystem walk, the `mov edx,4`
        // second call and the frame-counter `inc dword [rax]` are the function-defining behavior. Walk-back -0x52 to
        // the entry across the fixed-length prologue above. It is the last rung on purpose: a prologue that changes
        // LENGTH retires it through function_entry_site instead of hooking mid-instruction.

        // 4? 8B 49 60               mov rcx, [rcx+0x60]
        // 4? 8B 89 ?? ?? 00 00      mov rcx, [rcx+disp32]
        // E8 ?? ?? ?? ??            call <subsystem step>
        // BA 04 00 00 00            mov edx, 4
        // 4? 8B 4E ??               mov rcx, [rsi+d8]
        // E8 ?? ?? ?? ??            call <second step>
        // 4? 8B 86 ?? ?? 00 00      mov rax, [rsi+disp32]
        // FF 00                     inc dword [rax]
        // 4? 8B 5E 60               mov rbx, [rsi+0x60]
        Candidate::direct(
            "FrameUpdate_P3_UpdateStepBody",
            Pattern::literal(
                "4? 8B 49 60 4? 8B 89 ?? ?? 00 00 E8 ?? ?? ?? ?? BA 04 00 00 00 4? 8B 4E ?? E8 ?? ?? ?? ?? "
                "4? 8B 86 ?? ?? 00 00 FF 00 4? 8B 5E 60"
            ),
            -0x52
        ),
    };

    /**
     * @brief The frame-time HUD format string the update step formats its timings with.
     * @details The image holds exactly one copy of the literal and exactly one instruction references it, and that
     *          instruction sits inside the update step, so a StringXref anchor with XrefReturn::EnclosingFunction
     *          resolves the step's entry from the literal alone, with no byte pattern involved. It is the independent
     *          witness resolve_all_anchors() holds the FrameUpdate ladder against: a hook that runs engine calls must
     *          not arm on a coincidental byte match.
     */
    inline constexpr std::string_view FRAME_UPDATE_HUD_FORMAT = "%5.2f<br/>%5.2f ms<br/>%5.2f ms<br/>%5.2f / %5.2f GB";

    /**
     * @brief StructCopy - 0x40-byte struct-copy hotpath.
     *
     * Signature: `__int64(*)(dst, src)`. The function copies a partprefab wrapper-related struct field-by-field.
     * prefab_wrapper_swap installs an inline hook here and (when LT-active) substitutes carrier source wrappers with
     * target wrappers for the duration of the copy.
     *
     * The function reads the engine's StringInfo vtable sentinel through a `lea reg, [rip+disp32]` early in the body.
     * Every row wildcards that single RIP-rel displacement.
     *
     * The register allocation is compiler-owned and changes between builds: the zero register (rbp or r15) and
     * the register the sentinel loads into (rax or rbp) both move, and with them the REX byte and the ModRM of every
     * store that uses them. The rows keep the REX nibble of those stores and wildcard the register half of the ModRM.
     *
     * If these break, note that the function's shape is `dst,src -> mov [dst], 0 ; copy src->dst ; lea reg, [vtable] ;
     * mov [src], reg ; movzx-byte transfers from [src+8..src+0xA] into [dst+8..]`. Re-anchor on the byte-transfer
     * block (P3 below). It is the most function-specific shape and the least likely to shuffle.
     *
     * Entry layout, with the byte lengths that produce the walk-backs below:
     *     +0x00  48 89 5C 24 18 / 48 89 4C 24 08   rbx and rcx spills
     *     +0x0A  55 56 57 41 56 41 57              push run
     *     +0x11  48 83 EC 20                       sub rsp, 0x20
     *     +0x15  argument park, zeroing xor, the qword move and the sentinel store
     *     +0x2E  4? 89 ?? 0F B6 42 08 ...          <- P3 anchors here, so -0x2E
     *     +0x50  48 8B 42 10 ...                   <- P2 anchors here, so -0x50
     */
    inline const Candidate STRUCT_COPY_CANDIDATES[] = {
        // P1 - full prologue + first qword copy + vtable load. The single RIP-rel `lea reg, [rip+disp32]` that loads
        // the StringInfo vtable sentinel carries a wildcarded displacement. One match module-wide.
        //
        // The spill-and-push run between the rbx spill and the frame is compiler-owned (one build spills rbp and
        // pushes three, another pushes five), so one bounded gap spans it. The zeroing xor is 2 bytes for a legacy
        // register and 3 for r8-r15, so a second gap spans it. What makes the row unique is the argument park and
        // the `mov rax,[rdx] ; mov [rcx],rax` move into the sentinel store: the copy-constructor sibling with the
        // same prologue reads the source wrapper into rcx and refcounts it instead.

        // 48 89 5C 24 18         mov [rsp+0x18], rbx
        // [10-14]                rcx spill and the push run
        // 48 83 EC 20            sub rsp, 0x20
        // 4C 8B F2               mov r14, rdx
        // 48 8B F1               mov rsi, rcx
        // [2-3]                  xor r15d, r15d
        // 4? 89 ??               mov [rcx], r15
        // 48 8B 02               mov rax, [rdx]
        // 48 89 01               mov [rcx], rax
        // 48 8D ?? ?? ?? ?? ??   lea rbp, [rip+d32]
        // 48 89 ??               mov [rdx], rbp
        Candidate::direct(
            "PrefabWrapperSwap_StructCopy_P1_FullPrologueWithVtable",
            Pattern::literal(
                "48 89 5C 24 18 [10-14] 48 83 EC 20 4C 8B F2 48 8B F1 [2-3] 4? 89 ?? 48 8B 02 48 89 01 "
                "48 8D ?? ?? ?? ?? ?? 48 89 ??"
            )
        ),

        // A truncated-prologue tier is not possible here. A prologue anchor without the vtable lea matches a sibling
        // copier and several byte-identical prologue copies in system DLL .text sections, so any short-prologue window
        // returns more than one hit. P2 anchors deeper in the body rather than higher in the prologue.

        // P2 - pointer-move block that follows the packed byte transfer. Shape: read the +0x10 pointer out of the
        // source, write it to the destination, null the source slot, null the destination +0x18 slot, then move the
        // +0x18 pointer across. This ownership-transfer idiom (copy across, then clear the source) is what makes the
        // window unique. The zero register is the only compiler-owned operand in it, so its two stores keep their REX
        // nibble and the base half of their ModRM. It anchors at function start + 0x50.

        // 48 8B 42 10   mov rax, [rdx+0x10]
        // 48 89 41 10   mov [rcx+0x10], rax
        // 4? 89 ?A 10   mov [rdx+0x10], r15
        // 4? 89 ?9 18   mov [rcx+0x18], r15
        // 48 8B 42 18   mov rax, [rdx+0x18]
        // 48 89 41 18   mov [rcx+0x18], rax
        Candidate::direct(
            "PrefabWrapperSwap_StructCopy_P2_PointerMoveBlock",
            Pattern::literal("48 8B 42 10 48 89 41 10 4? 89 ?A 10 4? 89 ?9 18 48 8B 42 18 48 89 41 18"),
            -0x50
        ),

        // P3 - byte-transfer body anchor. The unique 4-byte payload copy (`movzx eax, byte ptr [rdx+8/9/A] ; mov
        // [rcx+8/9/A], al` x3) plus the `mov eax, [rdx+0xC] ; mov [rcx+0xC], eax` dword tail and the trailing
        // zero-store into `[rcx+0x10]`. One match module-wide. Walk-back -0x2E to function start.
        // Patch-survival: the byte-by-byte transfer shape is what the compiler emits when struct alignment is 1
        // (packed). It is a strong tell of this exact function and is unlikely to shuffle. The sentinel store that
        // opens the window and the zero-store that closes it carry compiler-owned registers, so both keep only their
        // REX nibble and, for the zero-store, the `[rcx]` base half of its ModRM.

        // 48 89 ??      mov [rdx], rbp
        // 0F B6 42 08   movzx eax, byte [rdx+0x8]
        // 88 41 08      mov [rcx+0x8], al
        // 0F B6 42 09   movzx eax, byte [rdx+0x9]
        // 88 41 09      mov [rcx+0x9], al
        // 0F B6 42 0A   movzx eax, byte [rdx+0xA]
        // 88 41 0A      mov [rcx+0xA], al
        // 8B 42 0C      mov eax, [rdx+0xC]
        // 89 41 0C      mov [rcx+0xC], eax
        // 4? 89 ?9 10   mov [rcx+0x10], r15
        Candidate::direct(
            "PrefabWrapperSwap_StructCopy_P3_ByteTransferBlock",
            Pattern::literal(
                "48 89 ?? 0F B6 42 08 88 41 08 0F B6 42 09 88 41 09 0F B6 42 0A 88 41 0A 8B 42 0C 89 41 0C 4? 89 ?9 10"
            ),
            -0x2e
        ),
    };

    // ItemNameTable bounded-window anchor patterns.
    //
    // These are NOT cascades. They are compiled patterns handed to `DMK::scan::scan` over a 0x40 to 0x80 byte LOCAL
    // scan inside a function whose start the cascade already resolved (via `SUB_TRANSLATOR_CANDIDATES`). Every
    // byte-pattern literal lives in this header.
    //
    // The `|` glyph marks the result point. The compiler folds it into the pattern's offset and `scan` returns the
    // marked address directly, so no call site adds it again.
    //
    // Consumed by `ItemNameTable::resolve_chain` in item_name_table.cpp.

    /**
     * @brief Step-1 anchor inside SubTranslator (current encoding).
     *
     * Locates the scratch-buffer call inside SubTranslator. The second `lea` encodes rsp-relative (`48 8D 4C 24 ??`,
     * 5 bytes) instead of the rbp-relative form (`48 8D 4D ??`, 4 bytes). The first `lea` (rdx, the homed item id) is
     * rbp-relative (`48 8D 55 ??`) under an rbp frame and rax-relative (`48 8D 50 ??`) under a `mov rax,rsp` frame, so
     * its ModRM keeps only the mod/reg nibble (`5?`) that both forms share. The row wildcards the disp8 slots, so a
     * stack-frame shift inside the same function does not require another anchor variant.
     *
     * Used as the FIRST pattern in a 0x80-byte scan window. The anchor offset `|` lands on the `E8` opcode, so the
     * match is the call instruction itself.
     */
    // 41 B8 01 00 00 00   mov r8d, 0x1
    // 48 8D 5? ??         lea rdx, [rax+d8]
    // 48 8D 4C 24 ??      lea rcx, [rsp+d8]
    // E8 ?? ?? ?? ??      call <rel32>   <- result offset
    inline constexpr Pattern NAMETABLE_SUB_TX_RSP_LEA_ANCHOR =
        Pattern::literal("41 B8 01 00 00 00 48 8D 5? ?? 48 8D 4C 24 ?? | E8 ?? ?? ?? ??");

    /**
     * @brief Step-1 anchor inside SubTranslator, for the rbp-relative second `lea`.
     *
     * The scan tries it after the rsp-relative anchor, inside the same 0x80-byte window.
     */
    // 41 B8 01 00 00 00   mov r8d, 0x1
    // 48 8D 5? ??         lea rdx, [rbp-d8]
    // 48 8D 4D ??         lea rcx, [rbp-d8]
    // E8 ?? ?? ?? ??      call <rel32>   <- result offset
    inline constexpr Pattern NAMETABLE_SUB_TX_RBP_LEA_ANCHOR =
        Pattern::literal("41 B8 01 00 00 00 48 8D 5? ?? 48 8D 4D ?? | E8 ?? ?? ?? ??");

    /**
     * @brief Step-2 anchor inside the item descriptor initializer: the iteminfo lookup call.
     *
     * The initializer reads its item id back out of the record it just filled (`movzx edx, word [rcx+8]`), loads the
     * iteminfo manager from its holder into rcx, and calls the manager's index lookup, `def *lookup(Manager *, u32)`,
     * as the very next instruction. The first such triple in the initializer serves the item. The row is used only
     * inside a 0x180-byte scan of the already-located initializer, so global uniqueness is not required.
     *
     * The id read keeps only its opcode and the `+0x08` field displacement, because its registers are compiler-owned.
     * The anchor offset `|` lands on the `48 8B 0D disp32` holder load: the consumer resolves the holder from the
     * disp32 at `match + 3` (length 7) and the lookup from the call's rel32 at `match + 8` (length 5).
     */
    // 0F B7 ?? 08            movzx edx, word [rcx+0x8]
    // 48 8B 0D ?? ?? ?? ??   mov rcx, [rip+d32]   <- result offset
    // E8 ?? ?? ?? ??         call <rel32>
    inline constexpr Pattern NAMETABLE_DESC_INIT_LOOKUP_ANCHOR =
        Pattern::literal("0F B7 ?? 08 | 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ??");

    /**
     * @brief Step-2 fallback inside the item descriptor initializer: the first manager load followed by a call.
     *
     * The scan tries it after NAMETABLE_DESC_INIT_LOOKUP_ANCHOR, inside the same window, for a build that reads the
     * item id into a different form before the load. The iteminfo load is the initializer's first RIP-relative load,
     * so the first `mov rcx, [rip+disp32]` that a `call rel32` follows directly is the same pair. The match lands on
     * the load, so the consumer reads both displacements at the same offsets as for the primary row.
     */
    // 48 8B 0D ?? ?? ?? ??   mov rcx, [rip+d32]   <- result offset
    // E8 ?? ?? ?? ??         call <rel32>
    inline constexpr Pattern NAMETABLE_DESC_INIT_LOOKUP_LOOSE_ANCHOR =
        Pattern::literal("48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ??");

    // dye_record_inject function targets.
    //
    // The dye-injection module installs an inline detour on DyeCopier that, post-trampoline, calls DyeCopy directly to
    // APPEND 16 fabricated ARMOR_MOD records to dst+120.
    //
    //   DyeCopier  : inline detour. Post-trampoline it appends 16 dye records through the DyeCopy primitive.
    //   DyeCopy    : 16-byte ARMOR_MOD record copy primitive. Resolved as a function pointer and called directly from
    //                the detour.
    //
    // Every P1 below must match exactly once module-wide. The DyeCopy prologue alone matches dozens of sites because
    // it is the engine's universal grow-and-emplace template. P1 there is therefore a body-shape anchor that locks
    // onto the unique 16-byte record-copy emitter (shl rcx,4 + add rcx,[rbx] + the field-by-field byte transfer
    // sequence). All other prologues are function-distinctive.
    //
    // If these break, each candidate comment names the anchor offset backed up to function start. Re-find the
    // function in the disassembler, capture the 24 to 40 byte window, wildcard volatile rel32 targets, and verify
    // uniqueness with a module-wide byte scan.

    /**
     * @brief DyeCopier - per-slot dye-record copy driver.
     *
     * Signature `__int64(*)(dst_iteminfo, src_iteminfo)` - copies primary fields then appends the 12-record dye
     * vector at src+120 into dst+120 through the DyeCopy primitive. dye_record_inject installs an inline detour here to
     * append 16 fabricated dye records post-trampoline (see `dye_copier_inline_detour` in dye_record_inject.cpp).
     *
     * The prologue spills rbx to its home slot, homes register arguments, saves the callee-saved registers the body
     * needs, then runs the field-by-field copy through the first 0x60 bytes of the iteminfo struct. No RIP-relative
     * bytes inside the chosen anchor windows - wildcards are not needed for addressing.
     *
     * Entry layout, with the byte lengths that produce the walk-backs:
     *     +0x00  48 89 5C 24 18                     mov [rsp+18],rbx
     *     +0x05  48 89 4C 24 08                     arg-home spill
     *     +0x0A  55 56 57 41 54 41 55 41 56 41 57   seven pushes
     *     +0x15  48 83 EC 20
     *     +0x19  48 8B F2 ...                       <- P2 anchors here, so -0x19
     *     +0x4D  C5 F8 10 42 28 ...                 <- P3 anchors here, so -0x4D
     */
    inline const Candidate DYE_COPIER_CANDIDATES[] = {
        // P1 - full prologue + first three field copies. The `48 8B F2 4C 8B F1` (mov rsi,rdx ; mov r14,rcx)
        // arg-shuffle followed by the qword/word/word field copies through [rdx+0..0xA] is unique to this
        // iteminfo-copy function. One match module-wide.
        //
        // Between the rbx spill and the frame allocation sit the arg-home spills and the push run. Both are
        // compiler-owned, and the compiler trades an arg-home spill for extra pushes between builds. One bounded gap
        // spans the whole run, so its length can move without retiring the row. The field-copy chain at the end makes
        // the row unique.

        // 48 89 5C 24 18   mov [rsp+0x18], rbx
        // [13-22]          arg-home spills and the push run
        // 48 83 EC 20      sub rsp, 0x20
        // 48 8B F2         mov rsi, rdx
        // 4C 8B F1         mov r14, rcx
        // 48 8B 02         mov rax, [rdx]
        // 48 89 01         mov [rcx], rax
        // 0F B7 42 08      movzx eax, word [rdx+0x8]
        Candidate::direct(
            "DyeCopier_P1_FullPrologue",
            Pattern::literal("48 89 5C 24 18 [13-22] 48 83 EC 20 48 8B F2 4C 8B F1 48 8B 02 48 89 01 0F B7 42 08")
        ),

        // P2 - post-shuffle anchor on the field-copy chain. Walk-back -0x19 to function start. Survives a future
        // build that drops or reorders the early callee-save pushes, because the field-copy shape is the
        // function-defining behavior.

        // 48 8B F2      mov rsi, rdx
        // 4C 8B F1      mov r14, rcx
        // 48 8B 02      mov rax, [rdx]
        // 48 89 01      mov [rcx], rax
        // 0F B7 42 08   movzx eax, word [rdx+0x8]
        // 66 89 41 08   mov [rcx+0x8], ax
        // 0F B7 42 0A   movzx eax, word [rdx+0xA]
        // 66 89 41 0A   mov [rcx+0xA], ax
        // 48 8B 42 10   mov rax, [rdx+0x10]
        // 48 89 41 10   mov [rcx+0x10], rax
        Candidate::direct(
            "DyeCopier_P2_FieldCopyChain",
            Pattern::literal(
                "48 8B F2 4C 8B F1 48 8B 02 48 89 01 0F B7 42 08 66 89 41 08 0F B7 42 0A 66 89 41 0A 48 8B 42 10 "
                "48 89 41 10"
            ),
            -0x19
        ),

        // P3 - mid-body AVX xmm copy. The `vmovups xmm0, [rdx+28h] ; vmovups [rcx+28h], xmm0` pair followed by the
        // `vmovsd` qword move and continued field copies is a unique SSE/AVX shape this function emits at offset
        // +0x4D. Walk-back -0x4D to function start. Its pattern lies entirely past the prologue, but its walk-back
        // still spans it, so a prologue that changes length retires this row through function_entry_site.

        // C5 F8 10 42 28   vmovups xmm0, [rdx+0x28]
        // C5 F8 11 41 28   vmovups [rcx+0x28], xmm0
        // C5 FB 10 4A 38   vmovsd xmm1, [rdx+0x38]
        // C5 FB 11 49 38   vmovsd [rcx+0x38], xmm1
        // 0F B7 42 40      movzx eax, word [rdx+0x40]
        // 66 89 41 40      mov [rcx+0x40], ax
        // 48 8B 42 48      mov rax, [rdx+0x48]
        // 48 89 41 48      mov [rcx+0x48], rax
        Candidate::direct(
            "DyeCopier_P3_AvxFieldCopy",
            Pattern::literal(
                "C5 F8 10 42 28 C5 F8 11 41 28 C5 FB 10 4A 38 C5 FB 11 49 38 0F B7 42 40 66 89 41 40 48 8B 42 48 "
                "48 89 41 48"
            ),
            -0x4d
        ),
    };

    /**
     * @brief DyeCopy - 16-byte ARMOR_MOD record-copy primitive.
     *
     * Signature `__int64(*)(vector_t* dst, const ArmorMod16* src)` - grows dst's 16-byte-stride array if needed, then
     * writes one record by reading fields from `[rdx+0..0xC]`. The dye detour calls this directly post-trampoline to
     * append fabricated dye records.
     *
     * The function prologue is the engine's universal grow-and-emplace template, with dozens of byte-identical
     * instances module-wide, so no row may rest on the prologue alone. What singles this one out is the 16-byte
     * record-copy emitter (shl by 4 for the stride ; add the array base ; the byte-by-byte transfer of channel /
     * R / G / B / 0xFF / repair_byte from [rdi+6..0xB] into the record). That shape is what makes this primitive the
     * "ARMOR_MOD writer" rather than a generic vector grow.
     *
     * If these break, re-anchor on the shift-by-4-stride + add-base-pointer + write-hash-u32 triplet
     * (`48 C1 E? 04 ; 48 03 1? ; 89 0?` in whichever cursor register the build picked). It is the function's
     * signature behavior, and a future build is unlikely to alter it without also redesigning the ARMOR_MOD record
     * layout. The cursor register is compiler-owned, which is why P2 and P3 wildcard the store destinations: anchor
     * on the shape, never on the register.
     *
     * Entry layout, with the byte lengths that produce the walk-backs:
     *     +0x00  48 89 5C 24 08 / 57 / 48 83 EC 20 / 48 8B D9 / 48 8B FA    prologue and arg capture
     *     +0x10  8B 49 08 / 8B 43 0C / 3B C1 / 77 ??                        count vs capacity, skip the grow
     *     +0x1A  the grow-size arithmetic and the grow call
     *     +0x41  the stride shift and record write                          <- P2 anchors here, so -0x41
     *     +0x75  the last byte-pair, count++ and epilogue                   <- P3 anchors here, so -0x75
     */
    inline const Candidate DYE_COPY_CANDIDATES[] = {
        // P1 - true prologue through the capacity check and the grow call. Shape: spill rbx, push rdi, take the 0x20
        // frame, capture both arguments, then read the live count from `[rcx+0x08]` and the capacity from
        // `[rbx+0x0C]` and skip the grow while the capacity still has room. The grow size is the engine's 1.5x rule,
        // `(3 * capacity + 1) >> 1`, clamped below via `cmovb` and above via `cmova`. The `ja` sits in a `[2-6]`
        // bounded gap, because the compiler owns both the jump distance and the jump width. One match module-wide.
        //
        // Anchoring at the entry is deliberate: it gives the cascade one row that does not depend on the grow-size
        // arithmetic at all, which is the part a compiler is most free to re-associate.

        // 48 89 5C 24 08         mov [rsp+0x8], rbx
        // 57                     push rdi
        // 48 83 EC 20            sub rsp, 0x20
        // 48 8B D9               mov rbx, rcx
        // 48 8B FA               mov rdi, rdx
        // 8B 49 08               mov ecx, [rcx+0x8]
        // 8B 43 0C               mov eax, [rbx+0xC]
        // 3B C1                  cmp eax, ecx
        // [2-6]                  ja <rel8 or rel32>
        // 8D 14 45 01 00 00 00   lea edx, [rax*2+0x1]
        // 03 D0                  add edx, eax
        // B8 01 00 00 00         mov eax, 0x1
        // D1 EA                  shr edx, 1
        // 3B D0                  cmp edx, eax
        // 0F 42 D0               cmovb edx, eax
        // 3B CA                  cmp ecx, edx
        // 0F 47 D1               cmova edx, ecx
        // 48 8B CB               mov rcx, rbx
        // E8 ?? ?? ?? ??         call <rel32>
        // 8B 53 08               mov edx, [rbx+0x8]
        // 8B 07                  mov eax, [rdi]
        // 48 C1 E2 04            shl rdx, 0x4
        // 48 03 13               add rdx, [rbx]
        // 89 02                  mov [rdx], eax
        Candidate::direct(
            "DyeCopy_P1_PrologueToGrowCheck",
            Pattern::literal(
                "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 48 8B FA 8B 49 08 8B 43 0C 3B C1 [2-6] 8D 14 45 01 00 00 00 "
                "03 D0 B8 01 00 00 00 D1 EA 3B D0 0F 42 D0 3B CA 0F 47 D1 48 8B CB E8 ?? ?? ?? ?? 8B 53 08 8B 07 "
                "48 C1 E2 04 48 03 13 89 02"
            )
        ),

        // P2 - 16-byte record-copy emitter body. The shift-by-4 / add-base / store-hash triplet computes the
        // next-record byte address (count<<4 = 16-byte stride), then the byte-by-byte transfers fan out: word
        // `[rdi+4..5]`, then singles for channel (`+6`), R (`+7`), G (`+8`), B (`+9`). This shape is what makes the
        // function the ARMOR_MOD writer. The row wildcards each store's destination register, because that is the
        // one part of this block register allocation moves. One match module-wide. Walk-back -0x41 to function
        // start.

        // 48 C1 E2 04   shl rdx, 0x4
        // 48 03 13      add rdx, [rbx]
        // 89 02         mov [rdx], eax
        // 0F B7 47 04   movzx eax, word [rdi+0x4]
        // 66 89 ?? 04   mov word [reg+0x4], reg
        // 0F B6 47 06   movzx eax, byte [rdi+0x6]
        // 88 ?? 06      mov byte [reg+0x6], reg
        // 0F B6 47 07   movzx eax, byte [rdi+0x7]
        // 88 ?? 07      mov byte [reg+0x7], reg
        // 0F B6 47 08   movzx eax, byte [rdi+0x8]
        // 88 ?? 08      mov byte [reg+0x8], reg
        // 0F B6 47 09   movzx eax, byte [rdi+0x9]
        // 88 ?? 09      mov byte [reg+0x9], reg
        Candidate::direct(
            "DyeCopy_P2_ArmorModRecordCopy",
            Pattern::literal(
                "48 C1 E2 04 48 03 13 89 02 0F B7 47 04 66 89 ?? 04 0F B6 47 06 88 ?? 06 0F B6 47 07 88 ?? 07 "
                "0F B6 47 08 88 ?? 08 0F B6 47 09 88 ?? 09"
            ),
            -0x41
        ),

        // P3 - tail of the byte-by-byte copy + post-write count++ + ret. The trailing field transfers from `[rdi+0xC]`
        // and the u16 at `[rdi+0xE]`, followed by `inc dword [rbx+8]` (count++) and the standard `pop rdi ; ret`
        // epilogue, are unique to this exact function shape. One match module-wide. Walk-back -0x7C to function start.
        // The `FF 43 08` count increment proves the dst is a vector with a count field at +8.

        // 0F B6 47 0C      movzx eax, byte [rdi+0xC]
        // 88 ?? 0C         mov byte [reg+0xC], reg
        // 0F B7 47 0E      movzx eax, word [rdi+0xE]
        // 66 89 ?? 0E      mov word [reg+0xE], reg
        // FF 43 08         inc [rbx+0x8]
        // 48 8B 5C 24 30   mov rbx, [rsp+0x30]
        // 48 83 C4 20      add rsp, 0x20
        // 5F               pop rdi
        // C3               ret
        Candidate::direct(
            "DyeCopy_P3_TailCountInc",
            Pattern::literal("0F B6 47 0C 88 ?? 0C 0F B7 47 0E 66 89 ?? 0E FF 43 08 48 8B 5C 24 30 48 83 C4 20 5F C3"),
            -0x7c
        ),
    };

    /**
     * @brief ColorPublisher - per-(dst, src) matInst publisher invoked from the matInst-list copy loop. color_override
     *        installs a MidHook here so every dst matInst exposed during a transmog apply gets its content_hash and
     *        slot cached into mat_inst_owner / carrier_set for the setter substitute to query.
     *
     * "ColorPublisher" is a mod-internal label. The engine writer family is
     * pa::ClientFrameEventChange{,Global}MaterialParameter. The cascade below resolves the target by AOB, so no
     * absolute address is recorded here.
     *
     * The prologue homes the first register argument, saves eight callee-saved registers (rbp, rbx, rsi, rdi,
     * r12-r15), then frames with `lea rbp,[rsp-disp8]; sub rsp, imm32`. Both frame immediates are compiler-owned and
     * are wildcarded in every row below. What identifies the function is the eight-push saved-reg run and the
     * arg-reload quad (r14<-r9, r12<-r8, r13<-rdx, r15<-rcx). Two parts of that shape are compiler-owned and differ
     * between builds: an optional r8 home store ahead of the rcx one, and the callee-saved registers r8 and r9 park
     * in.
     */
    inline const Candidate COLOR_PUBLISHER_CANDIDATES[] = {
        // P1 - full prologue through the arg-reload quad. The row wildcards both frame immediates, because the
        // frame size and the lea displacement shift whenever a patch adds or removes locals. The quad itself
        // identifies the function, and the row pins it. One match module-wide.

        // 48 89 4C 24 08         mov [rsp+0x8], rcx
        // 55                     push rbp
        // 53                     push rbx
        // 56                     push rsi
        // 57                     push rdi
        // 41 54                  push r12
        // 41 55                  push r13
        // 41 56                  push r14
        // 41 57                  push r15
        // 48 8D 6C 24 ??         lea rbp, [rsp-d8]
        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        // 4D 8B F1               mov r14, r9
        // 4D 8B E0               mov r12, r8
        // 4C 8B EA               mov r13, rdx
        // 4C 8B F9               mov r15, rcx
        Candidate::direct(
            "ColorPublisher_P1_FullPrologue",
            Pattern::literal(
                "48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? "
                "4D 8B F1 4D 8B E0 4C 8B EA 4C 8B F9"
            )
        ),

        // P2 - from the push run through the arg-reload quad and the zeroing that follows it. The two r9 / r8
        // parking moves keep only their source nibble (`?1` = from r9, `?0` = from r8), so a rotation of the
        // destination register does not retire the row. Walk-back -0x05 (the rcx home store) to function start.

        // 55                     push rbp
        // 53                     push rbx
        // 56                     push rsi
        // 57                     push rdi
        // 41 54                  push r12
        // 41 55                  push r13
        // 41 56                  push r14
        // 41 57                  push r15
        // 48 8D 6C 24 ??         lea rbp, [rsp-d8]
        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        // 4D 8B ?1               mov r14, r9
        // 4D 8B ?0               mov r12, r8
        // 4C 8B EA               mov r13, rdx
        // 4C 8B F9               mov r15, rcx
        // 33 F6                  xor esi, esi
        Candidate::direct(
            "ColorPublisher_P2_PushRunToArgReload",
            Pattern::literal(
                "55 53 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 4D 8B ?1 4D 8B ?0 4C 8B EA "
                "4C 8B F9 33 F6"
            ),
            -0x05
        ),

        // P3 - mid-body host-context load, entirely past the prologue and branch-free:
        //   mov rax,[rip+global]        ; the world/host singleton slot
        //   mov r10,[rax]
        //   mov reg,[r10+0x0004xxxx]    ; the sub-object this publisher runs against
        //   mov [rbp-X],reg ; mov [rbp+X],rsi ; lea rax,[rsp+X] ; mov [rbp+X],rax
        // The row wildcards the RIP displacement, the sub-object's destination register and every frame slot. The
        // load chain and the 0x0004xxxx sub-object displacement make the window unique. Walk-back -0x2F to function
        // start.
        //
        // Do not try to anchor this row on the permutations-token canary XOR (`xor r10b,al ; and r10b,1 ; or al,2`).
        // That bit-twiddle does not exist in the image. The host-context load is what this function reliably emits.

        // 48 8B 05 ?? ?? ?? ??   mov rax, [rip+d32]
        // 4C 8B 10               mov r10, [rax]
        // 49 8B ?? ?? ?? 04 00   mov rax, [r10+d32]
        // 48 89 ?? ??            mov [rbp-d8], rax
        // 48 89 75 ??            mov [rbp+d8], rsi
        // 48 8D 44 24 ??         lea rax, [rsp+d8]
        // 48 89 45 ??            mov [rbp+d8], rax
        Candidate::direct(
            "ColorPublisher_P3_HostContextLoad",
            Pattern::literal(
                "48 8B 05 ?? ?? ?? ?? 4C 8B 10 49 8B ?? ?? ?? 04 00 48 89 ?? ?? 48 89 75 ?? 48 8D 44 24 ?? 48 89 45 ??"
            ),
            -0x2f
        ),
    };

    /**
     * @brief host_scope OwnerVfunc1 - per-host owner-container vtable slot that invokes the matInst-list copy loop,
     *        which in turn dispatches the publisher. Mid-hooked by color_override::host_scope to capture rcx (the live
     *        owner container) for the player-vs-NPC election.
     *
     * The function is one of three byte-identical sibling thunks, so nothing inside the thunk can single it out. The
     * only discriminator is the preceding function, which is why both rows below anchor on that function's tail
     * epilogue plus the alignment padding and then walk FORWARD into the prologue.
     *
     * THREE byte-identical clones of this thunk exist. They differ only in two `call rel32` displacements, and those
     * displacements resolve to the SAME two absolute targets, so the three functions are literally the same code
     * emitted three times. No window cut from the thunk body can ever tell them apart.
     *
     * The clone these rows select is the one the vast majority of vtables reference, which maximizes what an
     * observational mid-hook sees. Because the hook only reads RCX and never alters control flow, resolving to a
     * different clone is harmless, but it observes far fewer containers. Prefer the most-referenced one when
     * re-deriving.
     *
     * @warning That leaves the preceding function as the only discriminator, so both rows cross inter-function
     *          padding, which aob-signatures.md normally forbids. P1 keeps the padding LITERAL. P2 spans it with a
     *          bounded gap, so a linker that rebalances the padding retires P1 only. If the preceding function's tail
     *          changes, both rows miss and the hook stays off. No row may silently resolve to a neighboring function.
     *          To re-derive the entry, read slot 66 of the vtable that holds HostScopeVfunc2 at slot 35 to get a
     *          clone, then take the clone whose own vtable the most constructors store.
     */
    inline const Candidate HOST_SCOPE_VFUNC1_CANDIDATES[] = {
        // P1 - preceding-function tail (a two-arm indirect-dispatch epilogue ending in `jmp rax`), then six bytes of
        // `CC` alignment, then the thunk prologue through its `xor r14d,r14d ; mov rdi,r9` head. The `|` marker sits
        // on the thunk entry, after the 20 bytes of tail and the 6 of padding, so the entry offset is part of the
        // matched bytes instead of a walk counted next to them.

        // 48 8B 41 78      mov rax, [rcx+0x78]
        // 49 8B C8         mov rcx, r8
        // 48 FF E0         jmp rax
        // 48 63 49 68      movsxd rcx, dword [rcx+0x68]
        // 49 03 C8         add rcx, r8
        // 48 FF E0         jmp rax
        // CC               int 3
        // CC               int 3
        // CC               int 3
        // CC               int 3
        // CC               int 3
        // CC               int 3
        // 48 89 5C 24 08   mov [rsp+0x8], rbx   <- result marker, the thunk entry
        // 48 89 6C 24 10   mov [rsp+0x10], rbp
        // 56               push rsi
        // 57               push rdi
        // 41 56            push r14
        // 48 83 EC 30      sub rsp, 0x30
        // 45 33 F6         xor r14d, r14d
        // 49 8B F9         mov rdi, r9
        Candidate::direct(
            "HostScopeVfunc1_P1_PrevTailPadStart",
            Pattern::literal(
                "48 8B 41 78 49 8B C8 48 FF E0 48 63 49 68 49 03 C8 48 FF E0 CC CC CC CC CC CC | 48 89 5C 24 08 "
                "48 89 6C 24 10 56 57 41 56 48 83 EC 30 45 33 F6 49 8B F9"
            )
        ),

        // P2 - the second dispatch arm of the same tail, the alignment padding as a `[0-15]` bounded gap, then the
        // same thunk head. The gap admits any padding width a 16-byte function alignment can produce, and the `|`
        // marker after it lands on the thunk entry whatever width the linker chose.

        // 48 63 49 68      movsxd rcx, dword [rcx+0x68]
        // 49 03 C8         add rcx, r8
        // 48 FF E0         jmp rax
        // [0-15]           int 3 alignment padding
        // 48 89 5C 24 08   mov [rsp+0x8], rbx   <- result marker, the thunk entry
        // 48 89 6C 24 10   mov [rsp+0x10], rbp
        // 56               push rsi
        // 57               push rdi
        // 41 56            push r14
        // 48 83 EC 30      sub rsp, 0x30
        // 45 33 F6         xor r14d, r14d
        // 49 8B F9         mov rdi, r9
        Candidate::direct(
            "HostScopeVfunc1_P2_PrevTailGapStart",
            Pattern::literal(
                "48 63 49 68 49 03 C8 48 FF E0 [0-15] | 48 89 5C 24 08 48 89 6C 24 10 56 57 41 56 48 83 EC 30 45 33 F6 "
                "49 8B F9"
            )
        ),
    };

    /**
     * @brief host_scope OwnerVfunc2 - sibling per-host owner-container vtable slot. Same role as Vfunc1 (capture rcx
     *        as the live owner container) but with a distinct prologue, so it admits a direct-prologue anchor without
     *        relying on the preceding function.
     */
    inline const Candidate HOST_SCOPE_VFUNC2_CANDIDATES[] = {
        // P1 - full prologue. Spills three args, pushes rdi/r14/r15, allocates 0x60 of stack, then loads rbx from
        // a2 and a1 into a register of the compiler's choosing, zeros r14d, and tests r9b (the inline-call
        // optimization flag arg). The 0x60 frame and the `xor r14d,r14d ; test r9b,r9b` flag test are what make this
        // prologue distinctive against the siblings. The row wildcards the a1 destination register, the volatile
        // part. One match module-wide.
        //
        // Whether an argument is homed to its stack slot or its register is pushed is compiler-owned, so re-measure
        // P2's walk-back whenever that split changes.

        // 48 89 5C 24 08   mov [rsp+0x8], rbx
        // 48 89 6C 24 10   mov [rsp+0x10], rbp
        // 48 89 74 24 18   mov [rsp+0x18], rsi
        // 57               push rdi
        // 41 56            push r14
        // 41 57            push r15
        // 48 83 EC 60      sub rsp, 0x60
        // 48 8B DA         mov rbx, rdx
        // 48 8B ??         mov reg, arg1
        // 45 33 F6         xor r14d, r14d
        // 45 84 C9         test r9b, r9b
        Candidate::direct(
            "HostScopeVfunc2_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 60 48 8B DA 48 8B ?? 45 33 F6 "
                "45 84 C9"
            )
        ),

        // P2 - post-arg-spill + frame setup + arg flag test. anchors past the three 5-byte arg-home stores, so the
        // walk-back is -0x0F. Independent of the arg-home block, which is the part of the prologue that reshapes
        // most. The 0x60 frame and the `xor r14d,r14d ; test r9b,r9b` flag test carry the match.

        // 57            push rdi
        // 41 56         push r14
        // 41 57         push r15
        // 48 83 EC 60   sub rsp, 0x60
        // 48 8B DA      mov rbx, rdx
        // 48 8B ??      mov reg, arg1
        // 45 33 F6      xor r14d, r14d
        // 45 84 C9      test r9b, r9b
        Candidate::direct(
            "HostScopeVfunc2_P2_PostArgSpillFlagTest",
            Pattern::literal("57 41 56 41 57 48 83 EC 60 48 8B DA 48 8B ?? 45 33 F6 45 84 C9"),
            -0xf
        ),

        // P3 - the owner-container vtable dispatch, entirely past the prologue. Shape: form `lea rdx,[rbx+8]`,
        // test the owner for null, `cmovz` to the fallback, load the vtable and call through a slot in its 0x3xx
        // range. Walk-back -0x3B to function start.
        //
        // The trailing `mov rbx,rax ; lea rdx,[rdi+8]` is load-bearing, not padding: the same
        // lea/test/cmovz/vtable-call shape repeats a second time later in this very function, and without the tail
        // the row matches both and fails require_unique.
        //
        // The row wildcards the vtable slot's low displacement byte, because a slot inserted anywhere ahead of it
        // interface shifts every later slot by 8. Keeping `03 00 00` literal holds the match to the 0x300 range and
        // is what stops the looser form from spreading to unrelated dispatches.

        // 48 8D 53 08         lea rdx, [rbx+0x8]
        // 48 85 DB            test rbx, rbx
        // 49 0F 44 D6         cmove rdx, r14
        // 48 8B 06            mov rax, [rsi]
        // 48 8B CE            mov rcx, rsi
        // FF 90 ?? 03 00 00   call qword [rax+d32]
        // 48 8B D8            mov rbx, rax
        // 48 8D 57 08         lea rdx, [rdi+0x8]
        Candidate::direct(
            "HostScopeVfunc2_P3_OwnerVtableDispatch",
            Pattern::literal(
                "48 8D 53 08 48 85 DB 49 0F 44 D6 48 8B 06 48 8B CE FF 90 ?? 03 00 00 48 8B D8 48 8D 57 08"
            ),
            -0x3b
        ),
    };

    /**
     * @brief PropertyByteSetter - 4-byte property descriptor's BYTE-variant write path. Mid-hooked by
     *        color_override::setter_substitute so the engine's per-property color writes can be redirected
     *        to user-chosen RGB values.
     *
     * The color descriptors written here are pa::PartPrefabMaterialParemeterSetEventData / ...FloatEventData (the
     * engine's "Paremeter" misspelling is intentional). "setter_substitute" is a mod-internal label.
     *
     * The function tests the descriptor's callback at `[rcx+0x78]`, falls through to a 4-byte equality test when
     * present, and tail-jumps to a downstream writer on mismatch. Sibling functions share the entire byte-compare
     * body but read the property bytes with wider loads instead of one at a time (`41 0F B6 00` at +0x29). No single
     * byte separates this function from all of them. See the discriminator note on the candidate table below for the
     * pair of struct offsets and the byte-by-byte chain that every row has to carry.
     */
    inline const Candidate SETTER_BYTE_CANDIDATES[] = {
        // BEWARE the near-clone that sits directly after this function. It shares the entire byte-compare chain and
        // differs only in its head (`mov rax,[rcx+0x98]` against `[rcx+0x78]`) and its second gate (`cmp [rcx+0xD8]`
        // against `[rcx+0xC8]`), so both gates have to be inside every window.
        //
        // The entry block is volatile across builds. A patch can invert the first test polarity (`74` je against `75`
        // jne), widen a branch, or insert another gate, which breaks any row that pins the old shape. P1 and P2 are
        // therefore a specific-then-general pair over the same window, and P3 loosens the first gate to its load
        // alone so a rewrite of the callback-present test cannot take all three down.

        // Why every row below spans a branch, against the usual rule, and why each branch is a bounded gap.
        //
        // This function and its near-clone differ in exactly TWO bytes across their entire bodies: the callback field
        // (`[rcx+0x78]` against `[rcx+0x98]`) at offset 0, and the second gate (`[rcx+0xC8]` against `[rcx+0xD8]`) at
        // offset 9. A short conditional jump sits between them, so no branch-free window can contain both, and
        // without both the row matches the clone too. There is no branch-free discriminator to prefer here. Every
        // branch therefore sits in a `[2-6]` bounded gap: the 2-byte rel8 form and the 6-byte `0F 8x rel32` form
        // both match, and a polarity flip (je against jne) matches too, because the gap carries no opcode. The
        // discriminating loads on both sides of each gap keep the selectivity.
        //
        // The family is larger than the one near-clone: five groups of two clones share this body. Only this group
        // compares the property bytes ONE AT A TIME (`movzx eax,byte [r8+n]` / `cmp [r9+n],al` for n = 0..3). The
        // other four use wider loads. That byte-by-byte chain is therefore mandatory in every row - the entry gates
        // alone match four functions.
        //
        // Every row starts at the entry, so no walk-back spans a variable-width branch. This function has no unwind
        // data (a leaf that touches no stack), so the exception-table check the other entry anchors get cannot catch
        // a stale walk-back here, which is one more reason the rows carry none.

        // P1 - entry gates through the SECOND byte compare. Most specific row.

        // 48 8B 41 78            mov rax, [rcx+0x78]
        // 48 85 C0               test rax, rax
        // [2-6]                  jne <rel8 or rel32>
        // 48 39 81 C8 00 00 00   cmp [rcx+0xC8], rax
        // [2-6]                  je <rel8 or rel32>
        // 45 33 C9               xor r9d, r9d
        // 4C 8D 52 F8            lea r10, [rdx-0x8]
        // 48 85 D2               test rdx, rdx
        // 48 63 51 70            movsxd rdx, dword [rcx+0x70]
        // 4D 0F 44 D1            cmove r10, r9
        // 83 FA FF               cmp edx, -0x1
        // [2-6]                  je <rel8 or rel32>
        // 41 0F B6 00            movzx eax, byte [r8]
        // 4D 8D 0C 12            lea r9, [r10+rdx]
        // 41 38 01               cmp [r9], al
        // [2-6]                  jne <rel8 or rel32>
        // 41 0F B6 40 01         movzx eax, byte [r8+0x1]
        // 41 38 41 01            cmp [r9+0x1], al
        Candidate::direct(
            "SetterByte_P1_FullPrologue",
            Pattern::literal(
                "48 8B 41 78 48 85 C0 [2-6] 48 39 81 C8 00 00 00 [2-6] 45 33 C9 4C 8D 52 F8 48 85 D2 48 63 51 70 "
                "4D 0F 44 D1 83 FA FF [2-6] 41 0F B6 00 4D 8D 0C 12 41 38 01 [2-6] 41 0F B6 40 01 41 38 41 01"
            )
        ),

        // P2 - same window, stopping after the FIRST byte compare. Survives a reflow of the compare chain's tail.

        // 48 8B 41 78            mov rax, [rcx+0x78]
        // 48 85 C0               test rax, rax
        // [2-6]                  jne <rel8 or rel32>
        // 48 39 81 C8 00 00 00   cmp [rcx+0xC8], rax
        // [2-6]                  je <rel8 or rel32>
        // 45 33 C9               xor r9d, r9d
        // 4C 8D 52 F8            lea r10, [rdx-0x8]
        // 48 85 D2               test rdx, rdx
        // 48 63 51 70            movsxd rdx, dword [rcx+0x70]
        // 4D 0F 44 D1            cmove r10, r9
        // 83 FA FF               cmp edx, -0x1
        // [2-6]                  je <rel8 or rel32>
        // 41 0F B6 00            movzx eax, byte [r8]
        // 4D 8D 0C 12            lea r9, [r10+rdx]
        // 41 38 01               cmp [r9], al
        Candidate::direct(
            "SetterByte_P2_GatesToFirstByteCompare",
            Pattern::literal(
                "48 8B 41 78 48 85 C0 [2-6] 48 39 81 C8 00 00 00 [2-6] 45 33 C9 4C 8D 52 F8 48 85 D2 48 63 51 70 "
                "4D 0F 44 D1 83 FA FF [2-6] 41 0F B6 00 4D 8D 0C 12 41 38 01"
            )
        ),

        // P3 - keeps only the callback LOAD of the first gate and puts the rest of that gate (the test and its branch,
        // 5 to 9 bytes today) in a `[4-10]` bounded gap, then opens on the second gate, which carries the clone
        // discriminator (0xC8 against the clone's 0xD8). Survives a rewrite of the callback-present test that keeps
        // the load first, and still starts at the entry.

        // 48 8B 41 78            mov rax, [rcx+0x78]
        // [4-10]                 test rax, rax ; jne <rel8 or rel32>
        // 48 39 81 C8 00 00 00   cmp [rcx+0xC8], rax
        // [2-6]                  je <rel8 or rel32>
        // 45 33 C9               xor r9d, r9d
        // 4C 8D 52 F8            lea r10, [rdx-0x8]
        // 48 85 D2               test rdx, rdx
        // 48 63 51 70            movsxd rdx, dword [rcx+0x70]
        // 4D 0F 44 D1            cmove r10, r9
        // 83 FA FF               cmp edx, -0x1
        // [2-6]                  je <rel8 or rel32>
        // 41 0F B6 00            movzx eax, byte [r8]
        // 4D 8D 0C 12            lea r9, [r10+rdx]
        // 41 38 01               cmp [r9], al
        Candidate::direct(
            "SetterByte_P3_LooseFirstGateToByteCompare",
            Pattern::literal(
                "48 8B 41 78 [4-10] 48 39 81 C8 00 00 00 [2-6] 45 33 C9 4C 8D 52 F8 48 85 D2 48 63 51 70 "
                "4D 0F 44 D1 83 FA FF [2-6] 41 0F B6 00 4D 8D 0C 12 41 38 01"
            )
        ),
    };

    /**
     * @brief ColorTokenInterner - shader-property name interner. Maps an ASCII property name (e.g. "_tintColorR") to
     *        a stable u32 token id used downstream by the dye/material setter pipeline. Called once per property by
     *        the two TLS-guarded registrars (one for dye-mask properties, one for tint and detail properties).
     *
     * The function lives in the `.tls` section. The body is large (0x86E bytes) and includes a once-only
     * `lock cmpxchg` guarded init path. That path allocates the hash table, sets the bucket-prime count (0x8E = 142)
     * and the sentinel cap (0x2FFFF), and publishes the state pointer to a module global. The interner_hook computes
     * that global from the publish store's RIP displacement and never hardcodes it. Subsequent calls take the table
     * lock, look up the name, and return either the existing token or a freshly minted one.
     *
     * Resolution lets color_override::interner_hook walk the body to locate the `qword = state` publish store and reach
     * the entries-array without scanning E8 trampolines through a registrar call site.
     */
    inline const Candidate COLOR_TOKEN_INTERNER_CANDIDATES[] = {
        // P1 - full Microsoft __fastcall prologue. The 4 shadow-store saves (`mov [rsp+disp8], rbx/r8d/rdx/rcx`)
        // wildcard their disp8 home-area offsets because the prototype's argument layout is the only thing that pins
        // them. The 7-register push run `55 56 57 41 54 41 55 41 56 41 57` (rbp/rsi/rdi/r12/r13/r14/r15) is the
        // distinctive head, because very few functions save all 7 callee-saved regs. The `lea rbp,[rsp-disp8]` frame
        // setup and the `sub rsp,imm32` stack allocation both wildcard compiler-owned sizes. The trailing `41 8B F9`
        // (mov edi, r9d) captures the sentinel-cap argument into a saved scratch register and pins this function
        // against any other 7-push function.

        // 48 89 5C 24 ??         mov [rsp+d8], rbx
        // 44 89 44 24 ??         mov [rsp+d8], r8d
        // 48 89 54 24 ??         mov [rsp+d8], rdx
        // 48 89 4C 24 ??         mov [rsp+d8], rcx
        // 55                     push rbp
        // 56                     push rsi
        // 57                     push rdi
        // 41 54                  push r12
        // 41 55                  push r13
        // 41 56                  push r14
        // 41 57                  push r15
        // 48 8D 6C 24 ??         lea rbp, [rsp-d8]
        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        // 41 8B F9               mov edi, r9d
        Candidate::direct(
            "ColorTokenInterner_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 ?? 44 89 44 24 ?? 48 89 54 24 ?? 48 89 4C 24 ?? 55 56 57 41 54 41 55 41 56 41 57 "
                "48 8D 6C 24 ?? 48 81 EC ?? ?? ?? ?? 41 8B F9"
            )
        ),

        // P2 - post-alloca early-exit anchor. Walks back -0x24 to reach the function start. The chain (sub rsp / mov
        // edi,r9d / mov r12,rdx / xor ebx,ebx / mov [rcx],ebx / test rdx,rdx) is the function's argument-validation
        // preamble: it captures the sentinel cap, mirrors the name pointer into r12, zeroes the output token (`*a1 =
        // 0`), then tests the name pointer for null. The literal sequence `4C 8B E2 33 DB 89 19 48 85 D2` (mov r12,rdx;
        // xor ebx,ebx; mov [rcx], ebx; test rdx,rdx) is unique to this function's entry contract. Survives prologue
        // reflows that affect the register save layout but keep the argument plumbing identical.

        // 48 81 EC ?? ?? ?? ??   sub rsp, imm32
        // 41 8B F9               mov edi, r9d
        // 4C 8B E2               mov r12, rdx
        // 33 DB                  xor ebx, ebx
        // 89 19                  mov [rcx], ebx
        // 48 85 D2               test rdx, rdx
        Candidate::direct(
            "ColorTokenInterner_P2_PostAllocaEarlyExit",
            Pattern::literal("48 81 EC ?? ?? ?? ?? 41 8B F9 4C 8B E2 33 DB 89 19 48 85 D2"),
            -0x24
        ),

        // P3 - deep-body cap-init magic-write anchor. Walks back -0x128 from the matched site to reach the function
        // start. After the once-only `lock cmpxchg` init guard succeeds, the function writes the four-constant
        // fingerprint below. That fingerprint survives wholesale prologue rewrites (e.g., a future patch swapping the
        // fastcall ABI for a different register save list) because the constants are dictated by the interner's
        // data-structure contract, not by compiler layout. The compiler can schedule a call between the two stores and
        // the allocator arguments, so a `[0-5]` gap absorbs one.
        //
        // The distance is the one thing this row cannot verify for itself: it spans the whole prologue and the
        // init-guard path, and both move whenever the compiler re-lays the function. Re-measure it against P1 on
        // every patch day. The registry validator rejects a value the exception table does not record as a function
        // begin, so a stale distance fails this row closed instead of hooking mid-instruction.
        //
        // 48 8B F3               mov rsi, rbx
        // C7 46 50 8E 00 00 00   mov [rsi+0x50], 0x8E     ; bucket prime
        // C7 46 54 FF FF 02 00   mov [rsi+0x54], 0x2FFFF  ; sentinel cap
        // [0-5]                  call <rel32>, when scheduled here
        // BA F8 FF 2F 00         mov edx, 0x2FFFF8        ; alloc size
        // 41 B8 10 00 00 00      mov r8d, 0x10            ; entry stride
        Candidate::direct(
            "ColorTokenInterner_P3_CapInitMagicWrite",
            Pattern::literal(
                "48 8B F3 C7 46 50 8E 00 00 00 C7 46 54 FF FF 02 00 [0-5] BA F8 FF 2F 00 41 B8 10 00 00 00"
            ),
            -0x128
        ),
    };

    /**
     * @brief Property-registration call-site walk patterns. Anchor the opcode run the compiler emits before every call
     *        into the ColorTokenInterner from the two TLS-guarded registrar functions (one for dye-mask properties,
     *        one for tint and detail properties). Each pattern is INTENTIONALLY multi-match, with one hit per property
     *        registration. The discovery walker enumerates every hit, decodes the `lea rdx` displacement to read the
     *        property name, and accepts only the entries whose strings appear in its known-property allow-list.
     *
     * All three rows share a 19-byte head, listed above P1 below.
     *
     * The middle instruction is the volatile one: the compiler is free to derive that operand from a counter
     * register (`lea r8d, [reg+1]`, 4 bytes) instead of materializing it, which changes the head LENGTH. Keep
     * COLOR_TOKEN_REGISTRAR_CALL_AOB_HEAD_LEN and these rows in step, or the walker decodes names from the wrong
     * address on every hit and discovery silently reports zero slots.
     *
     * An rcx-load and an `E8 disp32` call to the interner follow within a few bytes. The three patterns below anchor
     * on progressively wider windows of the call site. Together they survive a compiler reflow of any single one. The
     * walker scans with each pattern in turn and merges the hits (dedup by decoded slot address), so one pattern
     * losing its shape on a future patch is tolerated while at least one survives.
     *
     * P1 is the canonical superset and matches every registration site across the binary. P2 misses the
     * first-call-per-registrar entries, which load rcx from a preloaded table-base register through `mov rcx, reg`.
     * P3 covers exactly those first-call entries. Walking all three keeps the discoverer correct even if P1 loses its
     * shape, because the union of P2 and P3 covers the same site set as P1.
     */
    inline constexpr std::array<Pattern, 3> COLOR_TOKEN_REGISTRAR_CALL_AOBS = {{
        // P1 - 19-byte literal head. anchors on the run from `mov r9d, 0x2FFFF` through `lea rdx, [name]`.
        //
        // The middle instruction is the one the compiler is free to re-materialize: it can emit the operand as a
        // constant (`mov r8d, 1`, 6 bytes) or derive it from a counter register (`lea r8d, [reg+1]`, 4 bytes). Its
        // LENGTH is therefore part of the head, so COLOR_TOKEN_REGISTRAR_CALL_AOB_HEAD_LEN and the lea offset derived
        // from it must be re-measured together with these rows. A head length that disagrees with the pattern makes
        // the walker decode a name from the wrong address on every hit: every candidate then fails the allow-list,
        // discovery reports zero slots, and color override silently has nothing to bind.
        //
        // 41 B9 FF FF 02 00      mov r9d, 0x2FFFF   ; sentinel cap
        // 41 B8 01 00 00 00      mov r8d, 0x1       ; index arg, materialized as a constant
        // 48 8D 15 ?? ?? ?? ??   lea rdx, [rip+d32] ; property name
        Pattern::literal("41 B9 FF FF 02 00 41 B8 01 00 00 00 48 8D 15 ?? ?? ?? ??"),

        // P2 - head + lea-rcx-slot + call tail. Captures calls 2..N within each registrar (these load rcx via `lea
        // rcx, [rip+slot]` to the current property's backing storage). Tighter than P1 and survives a future compiler
        // reflow that changes the head shape as long as the rcx-load + call tail is preserved.
        //
        // 41 B9 FF FF 02 00      mov r9d, 0x2FFFF
        // 41 B8 01 00 00 00      mov r8d, 0x1
        // 48 8D 15 ?? ?? ?? ??   lea rdx, [rip+d32]
        // 48 8D 0D ?? ?? ?? ??   lea rcx, [rip+d32]
        // E8                     call <rel32>
        Pattern::literal("41 B9 FF FF 02 00 41 B8 01 00 00 00 48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E8"),

        // P3 - head + mov-rcx-reg + call tail. Captures the first registration call per registrar function (it loads
        // rcx from a preloaded table-base register through `mov rcx, rsi` or `mov rcx, rbx`). It matches only a
        // handful of sites: the two registrars, plus unrelated callers that share the shape and that the name
        // allow-list filters out.
        //
        // 41 B9 FF FF 02 00      mov r9d, 0x2FFFF
        // 41 B8 01 00 00 00      mov r8d, 0x1
        // 48 8D 15 ?? ?? ?? ??   lea rdx, [rip+d32]
        // 48 8B ??               mov reg, reg
        // E8                     call <rel32>
        Pattern::literal("41 B9 FF FF 02 00 41 B8 01 00 00 00 48 8D 15 ?? ?? ?? ?? 48 8B ?? E8"),
    }};

    /**
     * @brief Byte width of the literal head shared by all COLOR_TOKEN_REGISTRAR_CALL_AOBS candidates.
     * @details The walker steps the cursor past a matched anchor by this width before it scans for the next hit.
     */
    inline constexpr std::size_t COLOR_TOKEN_REGISTRAR_CALL_AOB_HEAD_LEN = 19;

    /**
     * @brief Number of walk-pattern variants in COLOR_TOKEN_REGISTRAR_CALL_AOBS.
     * @details A standalone constant, so a dependent compile-time expression (std::array sizing, an unrolled loop)
     *          does not have to rebind the array through a reference before it reads the extent. MSVC declines to
     *          treat `.size()` on a `const auto &` alias as a constant expression even when the underlying global is
     *          `inline constexpr`.
     */
    inline constexpr std::size_t COLOR_TOKEN_REGISTRAR_CALL_AOB_COUNT = COLOR_TOKEN_REGISTRAR_CALL_AOBS.size();

    /**
     * @brief Signature input for the skill lookup scan (`resolve_skill_lookup` in helm_audio_filter.cpp).
     *
     * The engine resolves a skill row through one index lookup per pa::*InfoManager class, `def *lookup(Manager *,
     * u32 index)`. The instances are byte-identical and take the manager in rcx, so no byte signature can tell the
     * SkillInfo instance apart from its siblings, and the instance itself names no manager global. Its CALL SITE
     * does: the caller loads the manager from its global into rcx and calls the lookup right after.
     *
     * The consumer therefore scans the hooked registrar's own body, which makes exactly that call for the skill tag
     * it registers. It enumerates every `mov rcx, [rip+disp32]` in a bounded window and keeps the first one that is
     * followed by a direct call into an index lookup (@ref STATIC_INFO_LOOKUP_BOUND_CHECK_AOB). The registrar makes no
     * lookup on any other manager in that window, so the shape names the SkillInfo pair. The window starts past the
     * hooked prologue, so a sibling mod that inline-hooks the registrar entry does not hide the load.
     *
     * A wrong pair cannot cause a wrong suppression: the filter acts only when the looked-up row reaches a
     * pa::GameAudioEffectBuffData instance, and a row of any other manager does not.
     *
     * The lookup bound-checks the index against the pa::StaticInfoManager2 count and returns the row's definition
     * pointer, or null for a miss. The consumer is SkillLookupFn in helm_audio_filter.cpp. Change it together with
     * this scan when the calling convention changes.
     */

    // 48 8B 0D ?? ?? ?? ??      mov rcx, [rip+d32]      ; manager global
    inline constexpr Pattern SKILL_MANAGER_LOAD_AOB = Pattern::literal("48 8B 0D ?? ?? ?? ??");

    /**
     * @brief The bound check every pa::*InfoManager index lookup opens with, `cmp edx,[rcx+COUNT_OFFSET]`.
     * @details It identifies the lookup family, not the instance. The displacement is
     *          static_info::COUNT_OFFSET (static_info_manager.hpp), so the two change together.
     */

    // 3B 51 20      cmp edx, [rcx+0x20]
    inline constexpr Pattern STATIC_INFO_LOOKUP_BOUND_CHECK_AOB = Pattern::literal("3B 51 20");

    /// Bytes of a candidate lookup's entry searched for the bound check.
    inline constexpr std::size_t STATIC_INFO_LOOKUP_HEAD_WINDOW = 0x30;

    /// Offset of the disp32 inside the `mov rcx,[rip+disp32]`.
    inline constexpr std::ptrdiff_t SKILL_MANAGER_LOAD_DISP_OFFSET = 3;
    /// Length of the `mov rcx,[rip+disp32]`, i.e. the RIP base for its disp32.
    inline constexpr std::ptrdiff_t SKILL_MANAGER_LOAD_LENGTH = 7;
    /// Bytes past the manager load in which the lookup call must start.
    inline constexpr std::size_t SKILL_LOOKUP_CALL_WINDOW = 0x10;
    /// Bytes of the registrar body the manager-load scan covers, counted from the entry.
    inline constexpr std::size_t SKILL_LOOKUP_REGISTRAR_WINDOW = 0x180;

    /**
     * @brief `pa::GameAudioEffectBuffData` vtable - the class marker we compare buff-instance vtable pointers against
     *        to identify muffle-class skills.
     *
     * Each `pa::GameAudioEffectBuffData` instance stores the address of vfunc[0] in its first qword. The chain walk in
     * helm_audio_filter.cpp resolves a tag's skill record -> per-level entry array -> first entry, then reads `*entry`
     * and compares against the value resolved here.
     *
     * Resolution strategy: AOB on the class's CONSTRUCTOR, then RipRelative mode over the constructor's
     * `lea rax,[rip+disp32]` to compute the absolute vtable address. A direct AOB scan on the vtable bytes cannot
     * work: `scan_executable_regions` accepts only execute-readable pages, and `.rdata` is not one.
     *
     * The constructor TAIL cannot identify this class on its own. The engine emits a sibling effect-buff class with
     * a byte-for-byte identical constructor from the `[rcx+0x78]` fill through the vtable store and the `[rcx+0x90]`
     * audio-class byte, so any tail-anchored window matches both and resolves to whichever sorts first, which is
     * the sibling's vtable. Widening the tail does not help. The bytes are the same however far back it reaches.
     *
     * What separates them sits at the constructor HEAD: the class id written to `[rcx+8]` and the flag byte at
     * `[rcx+0xA]`. Both byte rows below therefore span head to vtable LEA in one window. That span is deliberate -
     * it keeps the LEA's disp32 inside the matched bytes, so a field added anywhere in the constructor breaks the
     * match loudly instead of leaving the displacement pointing mid-instruction at a plausible wrong address.
     */
    inline const Candidate GAME_AUDIO_EFFECT_VTABLE_CANDIDATES[] = {
        // P1 - constructor head (class id + flag byte) through the vtable LEA and the audio-class byte
        // that follows the store. The row wildcards both `lea` displacements. Every other byte is a field-init op
        // of this one constructor. The resolved target is the vfunc[0] address, which is the value instances store
        // in their first qword.
        //
        // A row has to span head to LEA. A shorter window drops either the head discriminator (and then it matches the
        // sibling class too) or the LEA (and then there is no displacement to decode). To check a re-derived row, read
        // the vtable of the first level entry of skill 91000 in the live SkillInfo manager. It equals the resolved
        // address.

        // A `[40-96]` bounded gap skips the field fill between the audio-class byte at `[rcx+0x3A]` and the vtable
        // LEA. That run is the part the sibling class emits byte-for-byte, so skipping it costs no uniqueness: the
        // discriminator is the HEAD, and the tail after the marker still pins the vtable store. The length of that
        // run changes between builds independently of the head and the tail, so a bounded gap spans it where an exact
        // skip goes dead. The gap's upper bound stays short of the next function, so the tail can only match this
        // constructor's own vtable store. The resolver adds the gap width before it applies the `|` marker, so the
        // marker still lands on the second lea.
        //
        // 66 C7 41 08 56 02         mov word [rcx+0x8], 0x256
        // C6 41 0A 01               mov byte [rcx+0xA], 0x1
        // 33 D2                     xor edx, edx
        // 48 89 51 0C               mov [rcx+0xC], rdx
        // 66 C7 41 14 03 06         mov word [rcx+0x14], 0x603
        // 48 89 51 18               mov [rcx+0x18], rdx
        // 48 89 51 20               mov [rcx+0x20], rdx
        // 48 89 51 28               mov [rcx+0x28], rdx
        // 48 8D 05 ?? ?? ?? ??      lea rax, [rip+d32]
        // 48 89 41 30               mov [rcx+0x30], rax
        // B8 FF FF 00 00            mov eax, 0xFFFF
        // 66 89 41 38               mov [rcx+0x38], ax
        // 88 51 3A                  mov [rcx+0x3A], dl
        // [40-96]                   skipped run: the field fill up to the vtable store
        // 48 8D 05 ?? ?? ?? ??      lea rax, [rip+d32]   <- result offset
        // 48 89 01                  mov [rcx], rax
        // C6 81 ?? 00 00 00 03      mov byte [rcx+d32], 0x3
        Candidate::rip_relative(
            "GameAudioEffectVtable_P1_CtorHeadToVtableLea",
            Pattern::literal(
                "66 C7 41 08 56 02 C6 41 0A 01 33 D2 48 89 51 0C 66 C7 41 14 03 06 48 89 51 18 48 89 51 20 48 89 51 28 "
                "48 8D 05 ?? ?? ?? ?? 48 89 41 30 B8 FF FF 00 00 66 89 41 38 88 51 3A [40-96] "
                "| 48 8D 05 ?? ?? ?? ?? 48 89 01 C6 81 ?? 00 00 00 03"
            ),
            3,
            7
        ),

        // P2 - the class id and flag byte, then one gap over every field store, then the vtable store through the
        // return. It drops all of P1's interior fills, so a field added to or removed from the constructor leaves it
        // standing. The gap's upper bound stays short of the next constructor's vtable store.

        // 66 C7 41 08 56 02      mov word [rcx+0x8], 0x256
        // C6 41 0A 01            mov byte [rcx+0xA], 0x1
        // [100-160]              skipped run: every field fill up to the vtable store
        // 48 8D 05 ?? ?? ?? ??   lea rax, [rip+d32]   <- result offset
        // 48 89 01               mov [rcx], rax
        // C6 81 ?? 00 00 00 03   mov byte [rcx+d32], 0x3
        // 48 8B C1               mov rax, rcx
        // C3                     ret
        Candidate::rip_relative(
            "GameAudioEffectVtable_P2_ClassIdToCtorReturn",
            Pattern::literal(
                "66 C7 41 08 56 02 C6 41 0A 01 [100-160] "
                "| 48 8D 05 ?? ?? ?? ?? 48 89 01 C6 81 ?? 00 00 00 03 48 8B C1 C3"
            ),
            3,
            7
        ),
    };

    /**
     * @brief PlayerStatic: the engine global whose chain reaches the currently-controlled protagonist's
     *        pa::ServerChildOnlyInGameActor.
     * @details Used by helm_audio_filter.cpp for the Kliff init-race fallback. When the actor's CharacterAssets
     *          vector is not yet wired up (the first muffle event after world load), the asset-string scan returns
     *          Unknown. If the chain leaf here equals the host under classification, the filter attributes that host
     *          to Kliff, who is always the first-spawned protagonist and the controlled actor at world load.
     *
     *          Walk (runtime):
     *            *(static)         -> root container
     *            *(root  + 0x18)   -> pa::NwVirtualAsyncSession
     *            *(nwSes + 0xA0)   -> pa::ServerUserActor
     *            *(srvUA + 0xD0)   -> pa::ServerChildOnlyInGameActor (controlled)
     *
     *          P1 anchors on the writer site. P2 extends that same writer forward through the TLS-guarded
     *          null-check (jz + gs:0x58 TIB load + compare against `[r12+rdx]`), so the cascade still resolves when
     *          a future compiler reshuffles the scratch-id immediate within the same writer. P3 anchors on an
     *          unrelated reader site on the SafeLaunch / pre-character-spawn path. That is a completely different
     *          call graph, and it loads PlayerStatic as the first argument to an actor-query primitive. P3 keeps the
     *          cascade alive even when a future patch reshapes the whole writer function that P1 and P2 sit in.
     */
    inline const Candidate PLAYER_STATIC_CANDIDATES[] = {
        // P1 - unique writer site: the clearing store, then a follow-on load from [rdi+0xF8] and its null test. The
        // load's destination register is compiler-owned, so its ModRM keeps only the rdi base nibble (`?F`). Some
        // builds schedule the per-thread scratch-id load (`mov r12d, imm32`, 6 bytes) between the load and the test,
        // others move it past the null check, so a `[0-6]` gap spans it. The +0xF8 ABI offset and the writer+test
        // shape keep the site unique.

        // 4C 89 3D ?? ?? ?? ??   mov [rip+d32], r15
        // 48 8B ?F F8 00 00 00   mov rbx, [rdi+0xF8]
        // [0-6]                  mov r12d, imm32, when scheduled here
        // 48 85 ??               test rbx, rbx
        Candidate::rip_relative(
            "PlayerStatic_P1_WriterSite",
            Pattern::literal("4C 89 3D ?? ?? ?? ?? 48 8B ?F F8 00 00 00 [0-6] 48 85 ??"),
            3,
            7
        ),

        // P2 - writer site extended through the TLS-guard tail. Same store and field load as P1, then continues past
        // the null-check jz into the TIB load and the per-thread flag-byte compare. One `[2-16]` gap spans the jz in
        // either width plus whatever the compiler puts between it and the TIB load: nothing, or a TLS-init call and
        // the scratch-id load (`call rel32 ; mov ecx, imm32`). The trailing TLS+compare shape is unique text and pins
        // the writer. Its base register is nibble-wildcarded, because the scratch id lands in r12 or in rcx. The
        // RipRelative offsets are unchanged from P1 (disp_offset = 3, instr_end_offset = 7) because the store is still
        // the first instruction in the window.

        // 4C 89 3D ?? ?? ?? ??         mov [rip+d32], r15
        // 48 8B ?F F8 00 00 00         mov rbx, [rdi+0xF8]
        // [0-6]                        mov r12d, imm32, when scheduled here
        // 48 85 ??                     test rbx, rbx
        // [2-16]                       je <rel8 or rel32> ; call <rel32> ; mov ecx, imm32
        // 65 48 8B 04 25 58 00 00 00   mov rax, gs:[0x58]    ; TIB
        // 48 8B 10                     mov rdx, [rax]        ; TLS block
        // 4? 38 3C 1?                  cmp [rcx+rdx], r15b   ; flag test
        Candidate::rip_relative(
            "PlayerStatic_P2_WriterSiteTlsTail",
            Pattern::literal(
                "4C 89 3D ?? ?? ?? ?? 48 8B ?F F8 00 00 00 [0-6] 48 85 ?? [2-16] 65 48 8B 04 25 58 00 00 00 "
                "48 8B 10 4? 38 3C 1?"
            ),
            3,
            7
        ),

        // P3 - reader site on an orthogonal call graph (SafeLaunch / pre-character-spawn path). It loads PlayerStatic
        // into rcx as the first argument to an actor-query primitive. The remaining args are two xor-zeroed dwords and
        // an `lea rdx, [rsp+0x64]` out-pointer.
        // `mov rcx, [rip+disp32]` is 7 bytes (`48 8B 0D` + disp32). The load starts at pattern offset 11, so the
        // disp32 starts at offset 14 and the next instruction begins at offset 18. The RIP-rel target is
        // match + 18 + sign_extend(disp32). This row is genuinely independent from P1 and P2, so a patch that shuffles
        // only the writer function leaves it intact.

        // 45 33 C9               xor r9d, r9d          ; arg4 = 0
        // 45 33 C0               xor r8d, r8d          ; arg3 = 0
        // 48 8D 54 24 64         lea rdx, [rsp+0x64]   ; out int*
        // 48 8B 0D ?? ?? ?? ??   mov rcx, [rip+d32]    ; PlayerStatic   <- result offset
        // E8 ?? ?? ?? ??         call <rel32>          ; actor-query primitive
        Candidate::rip_relative(
            "PlayerStatic_P3_SafeLaunchReader",
            Pattern::literal("45 33 C9 45 33 C0 48 8D 54 24 64 | 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ??"),
            3,
            7
        ),
    };

    /**
     * @brief HelmAudioRegistrar: the per-tag passive-skill registrar the helm-audio filter hooks to drop muffle tags.
     * @details The engine invokes it once per `{u16 tag, u32 lvl}` audio-classifier entry on the equipped item
     *          (the iteminfo descriptor's skill vector). It reads the tag from `*r8`, the level from `r9`, and the
     *          character skill manager from `rcx`. The filter hooks the function entry inline and short-circuits the
     *          call (zero the status int, return) when the call matches the audio-classifier code path (a7==0, 8-byte
     *          {u16 tag, u16 0, u16 lvl, u16 0} buffer at `a3`) AND the resolved skill's first per-level entry
     *          classifies as `pa::GameAudioEffectBuffData` AND the host actor classifies as a configured protagonist.
     *          That drops the muffle tag set before the engine publishes it, which is what unmuffles voice under a
     *          plate helm.
     *          The gate derives muffle-class membership from the class vtable rather than from a hardcoded
     *          tag-id set, so it admits any future tag backed by the same class automatically. See
     *          helm_audio_filter.{cpp,hpp} for the gate rationale and the bypass-safety analysis on the single
     *          virtual call SUPPRESS bypasses.
     *
     *          Entry layout, with the byte lengths that produce the walk-backs in the candidate table:
     *            +0x00  44 89 4C 24 20             mov  [rsp+20h], r9d   ; home a4
     *            +0x05  48 89 54 24 10             mov  [rsp+10h], rdx   ; home a2
     *            +0x0A  55 53 56 57                push rbp/rbx/rsi/rdi  ; rbx is PUSHED here, not spilled
     *            +0x0E  41 54 41 55 41 56 41 57    push r12/r13/r14/r15
     *            +0x16  48 8D AC 24 ?? ?? FF FF    lea  rbp, [rsp-disp32]
     *            +0x1E  48 81 EC ?? ?? 00 00       sub  rsp, imm32
     *            +0x25  48 8B 41 08 ...            registry read and arg parking
     * @warning The register-save run alone is NOT unique. It matches several functions, so every row runs on into the
     *          registry read. Each row wildcards both frame immediates, which are compiler-owned. Pinning them buys
     *          no uniqueness the body read does not already provide, and costs the row on the next frame resize.
     *
     *          The compiler owns whether rbx is pushed inside the run or spilled to `[rsp+18h]` ahead of it, and the
     *          choice changes between builds. A spill moves the entry 5 bytes ahead of every row's anchor, so
     *          re-measure both walk-backs against P1 whenever the prologue changes.
     *
     *          The registrar stashes the registry at `[rbp-0x70]` and parks a2 in a register right after. Every row
     *          below keeps that `48 89 45 90 48 8B` run, with the a2 register wildcarded.
     */
    inline const Candidate HELM_AUDIO_REGISTRAR_CANDIDATES[] = {
        // P1 - full prologue, entry-anchored. dispOffset = 0 because the pattern starts exactly at the function entry.
        // The prologue alone matches several functions, so the row runs on into the `mov rax,[rcx+8]` body read to
        // single this one out. The row wildcards both frame immediates and the registers a1 and a2 park in.
        //
        // The first byte of this row MUST be the function's first byte. When the compiler spills rbx with a leading
        // `mov [rsp+18h],rbx` instead of pushing it, this row resolves to entry+5, inside the function: the inline
        // hook's trampoline then skips the rbx spill, and the epilogue restores rbx from a stack slot the spill never
        // wrote. function_entry_site rejects that value.

        // 44 89 4C 24 20            mov [rsp+0x20], r9d
        // 48 89 54 24 10            mov [rsp+0x10], rdx
        // 55                        push rbp
        // 53                        push rbx
        // 56                        push rsi
        // 57                        push rdi
        // 41 54                     push r12
        // 41 55                     push r13
        // 41 56                     push r14
        // 41 57                     push r15
        // 48 8D AC 24 ?? ?? FF FF   lea rbp, [rsp-d32]
        // 48 81 EC ?? ?? 00 00      sub rsp, imm32
        // 48 8B 41 08               mov rax, [rcx+0x8]
        // 4C 8B ??                  mov r12, rcx
        // 48 89 45 90               mov [rbp-0x70], rax
        // 48 8B ??                  mov rsi, rdx
        Candidate::direct(
            "HelmAudioRegistrar_P1_FullPrologue",
            Pattern::literal(
                "44 89 4C 24 20 48 89 54 24 10 55 53 56 57 41 54 41 55 41 56 41 57 "
                "48 8D AC 24 ?? ?? FF FF 48 81 EC ?? ?? 00 00 48 8B 41 08 4C 8B ?? 48 89 45 90 48 8B ??"
            )
        ),

        // P2 - post-prologue lea+sub+arg-stash chain at entry+0x16, past SafetyHook's 5-byte JMP window so the
        // resolver still works after a sibling inline-hooks the entry. The wildcarded lea/sub frame pair followed by
        // `mov rax,[rcx+8]` / `mov <a1reg>,rcx` / `mov [rbp-0x70],rax` / `mov <a2reg>,rdx` is what makes it unique.
        // The frame pair alone is not. dispOffset = -0x16 walks back to the entry.

        // 48 8D AC 24 ?? ?? FF FF   lea rbp, [rsp-d32]
        // 48 81 EC ?? ?? 00 00      sub rsp, imm32
        // 48 8B 41 08               mov rax, [rcx+0x8]
        // 4C 8B ??                  mov r12, rcx
        // 48 89 45 90               mov [rbp-0x70], rax
        // 48 8B ??                  mov rsi, rdx
        Candidate::direct(
            "HelmAudioRegistrar_P2_PostPrologue",
            Pattern::literal("48 8D AC 24 ?? ?? FF FF 48 81 EC ?? ?? 00 00 48 8B 41 08 4C 8B ?? 48 89 45 90 48 8B ??"),
            -0x16
        ),

        // P3 - deep body anchor at entry+0x25. Lands well past the 5-byte SafetyHook JMP window, so it still
        // resolves when a sibling mod inline-hooks the entry, and it shares no bytes with the prologue that P1 and P2
        // both depend on.
        //
        // Shape: the skill-registry read and arg parking, then the walk into the registry's `+0x68` sub-object and
        // its field that the registrar dispatches through, listed below.
        //
        // Do NOT re-anchor this row on the thread-local-flag preamble (`gs:58` + an indexed TLS slot + a cmovnz)
        // that also appears near here. That shape is generic, it occurs in unrelated functions, and its TLS slot
        // index changes per binary, so it retires itself on a rebuild while every other byte holds.
        //
        // The row wildcards the registers the arguments park in, and the low half of the `+0x1A0` displacement,
        // since a field offset inside that sub-object can shift without the surrounding shape changing. The `+0x68`
        // walk and the arg-parking head are what carry the uniqueness. The `00 00` high half keeps the second
        // displacement pinned to a sub-0x10000 field offset.

        // 48 8B 41 08            mov rax, [rcx+0x8]    ; a1->registry
        // 4C 8B ??               mov r12, rcx
        // 48 89 45 90            mov [rbp-0x70], rax
        // 48 8B ??               mov rsi, rdx          ; a2
        // 33 D2                  xor edx, edx
        // 4? 8B ??               mov edi, r9d          ; a4
        // 4D 8B E8               mov r13, r8           ; a3
        // 48 8B 40 68            mov rax, [rax+0x68]   ; registry sub-object
        // 48 8B 88 ?? ?? 00 00   mov rcx, [rax+d32]    ; dispatch field
        Candidate::direct(
            "HelmAudioRegistrar_P3_RegistrySubObjectWalk",
            Pattern::literal(
                "48 8B 41 08 4C 8B ?? 48 89 45 90 48 8B ?? 33 D2 4? 8B ?? 4D 8B E8 48 8B 40 68 48 8B 88 ?? ?? 00 00"
            ),
            -0x25
        ),
    };

    /**
     * @brief ComponentParamSlot - get-or-create one entry of a scene component's parameter-slot table.
     *
     * Signature `void *f(void **table, uint32_t slot)`. The body reads `table[slot]` and returns a live entry after it
     * clears the entry's dirty state. An empty entry gets an allocation through a switch over the slot kinds. Every
     * caller null-checks the returned slot, never the table. ComponentParamTable hands out the table.
     *
     * Body layout, as the three rows below sign it:
     *
     *   entry   prologue, `rbx = table`, `edi = slot`, `rsi = table[slot]`, `test rsi,rsi`, `je <create>`
     *   +0x20   live entry: `cmp byte [rsi+0x48],3`, a vtable call, a locked counter bump, `mov byte [rsi+0x48],0`
     *   +0x4D   create: bound check on the slot kind
     *   +0x56   a byte index table and a dword offset table off the image base, then an indirect jump into one
     *           allocator case per kind
     *
     * param_slot_guard hooks the entry and returns null for a table that holds no slots. See param_slot_guard.hpp.
     */
    inline const Candidate COMPONENT_PARAM_SLOT_CANDIDATES[] = {
        // P1 - the full prologue through the slot read and its null test. Entry-anchored. The row stops before the
        // `je <create>`, because its rel8 form turns into rel32 when the create path moves. The row wildcards the frame
        // size, which the compiler owns. The `[rcx+rdi*8]` slot read carries the uniqueness.

        // 48 89 5C 24 10   mov [rsp+0x10], rbx
        // 48 89 6C 24 18   mov [rsp+0x18], rbp
        // 56               push rsi
        // 57               push rdi
        // 41 56            push r14
        // 48 83 EC ??      sub rsp, imm8
        // 48 8B D9         mov rbx, rcx
        // 8B FA            mov edi, edx
        // 48 8B 34 F9      mov rsi, [rcx+rdi*8]
        // 48 85 F6         test rsi, rsi
        Candidate::direct(
            "ComponentParamSlot_P1_PrologueThroughSlotRead",
            Pattern::literal(
                "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC ?? 48 8B D9 8B FA 48 8B 34 F9 48 85 F6"
            )
        ),

        // P2 - the live-entry block at entry+0x20, past every stolen span of an inline hook on the entry. It shares no
        // bytes with P1. The dirty test, the vtable call through `rdx`, the locked 16-bit counter bump indexed by the
        // call result, and the dirty-flag clear make it unique. A `[2-6]` gap spans the `jne` over the call, because
        // the compiler owns its width. The row wildcards the low half of the vtable slot offset and of the counter
        // array offset. Walk back 0x20 to the entry. Re-measure it whenever the prologue changes.

        // 80 7E 48 03            cmp byte [rsi+0x48], 0x3
        // [2-6]                  jne <clear>
        // 48 8B 0E               mov rcx, [rsi]
        // 48 8B 91 ?? ?? 00 00   mov rdx, [rcx+d32]       ; vtable slot
        // 48 8B CE               mov rcx, rsi
        // FF D2                  call rdx
        // 0F B6 C8               movzx ecx, al
        // 66 F0 FF 84 4B ?? ?? 00 00   lock inc word [rbx+rcx*2+d32]
        // C6 46 48 00            mov byte [rsi+0x48], 0x0
        // 48 8B C6               mov rax, rsi
        Candidate::direct(
            "ComponentParamSlot_P2_LiveEntryDirtyClear",
            Pattern::literal(
                "80 7E 48 03 [2-6] 48 8B 0E 48 8B 91 ?? ?? 00 00 48 8B CE FF D2 0F B6 C8 66 F0 FF 84 4B ?? ?? 00 00 "
                "C6 46 48 00 48 8B C6"
            ),
            -0x20
        ),

        // P3 - the create path's slot-kind dispatch at entry+0x56, after the bound check on the slot kind. It shares no
        // bytes with P1 or P2. The row starts past the bound check, so a new slot kind that raises the bound leaves it
        // intact. The byte index table, the dword offset table, and the `xor r14d,r14d` ahead of the indirect jump make
        // it unique. The row wildcards both table displacements and the image-base displacement. Walk back 0x56 to the
        // entry. Re-measure it on every patch.

        // 8B C2                        mov eax, edx
        // 4C 8D 05 ?? ?? ?? ??         lea r8, [image base]
        // 41 0F B6 84 00 ?? ?? ?? ??   movzx eax, byte [r8+rax+d32]   ; slot kind -> case index
        // 41 8B 8C 80 ?? ?? ?? ??      mov ecx, [r8+rax*4+d32]        ; case index -> case RVA
        // 49 03 C8                     add rcx, r8
        // 45 33 F6                     xor r14d, r14d
        // FF E1                        jmp rcx
        Candidate::direct(
            "ComponentParamSlot_P3_SlotKindDispatch",
            Pattern::literal(
                "8B C2 4C 8D 05 ?? ?? ?? ?? 41 0F B6 84 00 ?? ?? ?? ?? 41 8B 8C 80 ?? ?? ?? ?? 49 03 C8 45 33 F6 FF E1"
            ),
            -0x56
        ),
    };

    /**
     * @brief ComponentParamTable - the lazy accessor of a scene component's parameter-slot table.
     *
     * Signature `void **f(void *component)`. It returns the table at `component+0x230`, and calls
     * ComponentParamTableCreate first when the field is null. It null-checks neither the component's render data nor
     * the created table. Most callers pass the result to ComponentParamSlot. Some read a slot or write a flag byte
     * through it directly.
     */
    inline const Candidate COMPONENT_PARAM_TABLE_CANDIDATES[] = {
        // P1 - the prologue through the null test of the table field and the two render-data loads of the create path.
        // Entry-anchored. A `[2-6]` gap spans the branch, because the compiler owns its width. The row wildcards the
        // frame size and every component field offset, which move when the component grows.

        // 40 53                     push rbx
        // 48 83 EC ??               sub rsp, imm8
        // 48 83 B9 ?? ?? 00 00 00   cmp qword [rcx+d32], 0x0   ; table field
        // 48 8B D9                  mov rbx, rcx
        // [2-6]                     jne <return>
        // 48 8B 91 ?? ?? 00 00      mov rdx, [rcx+d32]
        // 41 B1 01                  mov r9b, 0x1
        // 4C 8B 81 ?? ?? 00 00      mov r8, [rcx+d32]
        Candidate::direct(
            "ComponentParamTable_P1_PrologueThroughCreateArgs",
            Pattern::literal(
                "40 53 48 83 EC ?? 48 83 B9 ?? ?? 00 00 00 48 8B D9 [2-6] 48 8B 91 ?? ?? 00 00 41 B1 01 "
                "4C 8B 81 ?? ?? 00 00"
            )
        ),

        // P2 - the create path at entry+0x13, past every stolen span of an inline hook on the entry. The scale load
        // into xmm2 is what separates it from other two-field reads. Walk back 0x13 to the entry. Re-measure it
        // whenever the prologue changes.

        // 48 8B 91 ?? ?? 00 00         mov rdx, [rcx+d32]
        // 41 B1 01                     mov r9b, 0x1
        // 4C 8B 81 ?? ?? 00 00         mov r8, [rcx+d32]
        // 48 8B 42 ??                  mov rax, [rdx+d8]
        // C4 C1 7A 10 90 ?? ?? 00 00   vmovss xmm2, dword [r8+d32]
        Candidate::direct(
            "ComponentParamTable_P2_CreateArgsToScaleLoad",
            Pattern::literal(
                "48 8B 91 ?? ?? 00 00 41 B1 01 4C 8B 81 ?? ?? 00 00 48 8B 42 ?? C4 C1 7A 10 90 ?? ?? 00 00"
            ),
            -0x13
        ),

        // P3 - the resource select, the create call, and the epilogue at entry+0x3F. It shares no bytes with P1 or P2.
        // The `+0x68` adjust is the resource field the create call receives by address. Walk back 0x3F to the entry.

        // 0F B6 42 ??            movzx eax, byte [rdx+d8]
        // 48 8B 54 C4 ??         mov rdx, [rsp+rax*8+d8]
        // 48 83 C2 68            add rdx, 0x68
        // E8 ?? ?? ?? ??         call <rel32>
        // 48 8B 83 ?? ?? 00 00   mov rax, [rbx+d32]
        // 48 83 C4 ??            add rsp, imm8
        // 5B                     pop rbx
        // C3                     ret
        Candidate::direct(
            "ComponentParamTable_P3_ResourceSelectToEpilogue",
            Pattern::literal(
                "0F B6 42 ?? 48 8B 54 C4 ?? 48 83 C2 68 E8 ?? ?? ?? ?? 48 8B 83 ?? ?? 00 00 48 83 C4 ?? 5B C3"
            ),
            -0x3f
        ),
    };

    /**
     * @brief ComponentParamTableCreate - allocates and fills a scene component's parameter-slot table.
     *
     * Signature `void f(void *component, void **resource_data, float scale, bool run_setup)`. It stores the new table
     * at `component+0x230`, then reads the material name through `(*resource_data)+0x18` without a null check. The
     * shared placeholder resource of a part with no mesh of its own holds null in that field. ComponentParamTable calls
     * it, and two interaction effects inline the accessor and call it directly, so a guard on the accessor alone misses
     * them.
     */
    inline const Candidate COMPONENT_PARAM_TABLE_CREATE_CANDIDATES[] = {
        // P1 - the full prologue through the address of the table field. Entry-anchored. The row wildcards the frame
        // immediates and the field offset.

        // 48 89 5C 24 18         mov [rsp+0x18], rbx
        // 44 88 4C 24 20         mov [rsp+0x20], r9b
        // 48 89 54 24 10         mov [rsp+0x10], rdx
        // 55                     push rbp
        // 56                     push rsi
        // 57                     push rdi
        // 41 54                  push r12
        // 41 55                  push r13
        // 41 56                  push r14
        // 41 57                  push r15
        // 48 83 EC ??            sub rsp, imm8
        // C5 F8 29 74 24 ??      vmovaps [rsp+d8], xmm6
        // C5 F8 28 F2            vmovaps xmm6, xmm2
        // 4C 8B FA               mov r15, rdx
        // 48 8B E9               mov rbp, rcx
        // 48 8D B1 ?? ?? 00 00   lea rsi, [rcx+d32]
        Candidate::direct(
            "ComponentParamTableCreate_P1_FullPrologue",
            Pattern::literal(
                "48 89 5C 24 18 44 88 4C 24 20 48 89 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 83 EC ?? "
                "C5 F8 29 74 24 ?? C5 F8 28 F2 4C 8B FA 48 8B E9 48 8D B1 ?? ?? 00 00"
            )
        ),

        // P2 - the argument parking at entry+0x24 through the TIB load that follows the first call. Walk back 0x24 to
        // the entry. Re-measure it whenever the prologue changes.

        // C5 F8 28 F2                  vmovaps xmm6, xmm2
        // 4C 8B FA                     mov r15, rdx
        // 48 8B E9                     mov rbp, rcx
        // 48 8D B1 ?? ?? 00 00         lea rsi, [rcx+d32]
        // E8 ?? ?? ?? ??               call <rel32>
        // B9 ?? ?? 00 00               mov ecx, imm32
        // 65 48 8B 04 25 58 00 00 00   mov rax, gs:[0x58]
        Candidate::direct(
            "ComponentParamTableCreate_P2_ArgParkToTibLoad",
            Pattern::literal(
                "C5 F8 28 F2 4C 8B FA 48 8B E9 48 8D B1 ?? ?? 00 00 E8 ?? ?? ?? ?? B9 ?? ?? 00 00 "
                "65 48 8B 04 25 58 00 00 00"
            ),
            -0x24
        ),

        // P3 - the unguarded read itself at entry+0xD1: `*resource_data`, its `+0x18` field, and the name behind it. It
        // shares no bytes with P1 or P2. Walk back 0xD1 to the entry.

        // 49 8B 07               mov rax, [r15]
        // 48 8B 48 18            mov rcx, [rax+0x18]
        // 48 8D 54 24 ??         lea rdx, [rsp+d8]
        // 48 8B 09               mov rcx, [rcx]
        // E8 ?? ?? ?? ??         call <rel32>
        // 48 8B 05 ?? ?? ?? ??   mov rax, [rip+d32]
        // 48 8B 08               mov rcx, [rax]
        Candidate::direct(
            "ComponentParamTableCreate_P3_UnguardedNameRead",
            Pattern::literal(
                "49 8B 07 48 8B 48 18 48 8D 54 24 ?? 48 8B 09 E8 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 48 8B 08"
            ),
            -0xd1
        ),
    };

    /**
     * @enum AnchorId
     * @brief Every address the mod resolves at startup. The enumerator order IS the registry table order.
     * @warning Index the results through these enumerators and never through a literal: inserting a row otherwise
     *          silently re-points every later consumer.
     */
    enum class AnchorId : std::size_t
    {
        /// SlotPopulator function entry, called directly rather than hooked (code).
        SlotPopulator,
        /// IndexedStringA lookup routine entry, the RIP anchor for the slot-hash scan (code).
        MapLookup,
        /// SubTranslator function entry (code).
        SubTranslator,
        /// SafeTearDown function entry (code).
        SafeTearDown,
        /// InitSwapEntry function entry (code).
        InitSwapEntry,
        /// PartSlotRefresh function entry (code).
        PartSlotRefresh,
        /// SlotTagToHandle function entry (code).
        SlotTagToHandle,
        /// PartAddShow function entry (code).
        PartAddShow,
        /// Module-static slot for the root world-system global (data).
        WorldSystem,
        /// StringInfo registry struct (data).
        StringInfoRegistry,
        /// StringInfo entry-sentinel vtable (data, .rdata).
        StringInfoVtable,
        /// Loader registry holder (data).
        LoaderRegistry,
        /// StructCopy hotpath entry (code).
        StructCopy,
        /// NaturalPipeline function entry (code).
        NaturalPipeline,
        /// UnlinkByWrapper function entry (code).
        UnlinkByWrapper,
        /// PartListMerge function entry (code).
        PartListMerge,
        /// PartDescriptorBuild function entry (code).
        PartDescriptorBuild,
        /// DyeCopy function entry, called directly by the dye-record injector (code).
        DyeCopy,
        /// DyeCopier function entry, the dye-injection hook site (code).
        DyeCopier,
        /// Color publisher mid-hook site (code).
        ColorPublisher,
        /// First per-host owner-container vfunc, a mid-hook site (code).
        HostScopeVfunc1,
        /// Second per-host owner-container vfunc, a mid-hook site (code).
        HostScopeVfunc2,
        /// Per-channel property setter, a mid-hook site (code).
        SetterByte,
        /// Color-token interner function entry (code).
        ColorTokenInterner,
        /// pa::GameAudioEffectBuffData vtable (data, .rdata).
        GameAudioEffectVtable,
        /// Engine player-static slot reaching the controlled protagonist (data).
        PlayerStatic,
        /// Passive-skill registrar entry, the helm-audio hook site (code).
        HelmAudioRegistrar,
        /// Per-frame update step of the main loop, the game-thread mailbox hook site (code).
        FrameUpdate,
        /// Enclosing function of the frame-time HUD format literal, the string-xref witness for FrameUpdate (code).
        FrameUpdateXref,
        /// Component parameter-slot get-or-create entry, the param-slot guard hook site (code).
        ComponentParamSlot,
        /// Lazy accessor of a component's parameter-slot table, a param-slot guard hook site (code).
        ComponentParamTable,
        /// Creator of a component's parameter-slot table, a param-slot guard hook site (code).
        ComponentParamTableCreate,
        Count
    };

    /**
     * @brief Resolves the whole anchor table in one parallel pass and records every address.
     * @details Grades the candidate patterns offline first, then resolves. Each entry's validator rejects a value
     *          outside the host image, and a code entry additionally rejects a site whose first byte cannot begin an
     *          instruction, so a freak match degrades to a clean miss instead of a hook on an unrelated address.
     * @note Setup/control-plane only: the pass spawns a worker pool. Never call it under the loader lock.
     */
    void resolve_all_anchors();

    /**
     * @brief The address recorded for @p id, or 0 when its ladder missed.
     * @note Callback-safe after resolve_all_anchors() returns: a plain read of write-once storage.
     */
    [[nodiscard]] std::uintptr_t anchor_address(AnchorId id) noexcept;

    /**
     * @brief The per-anchor drift report, for the startup quality summary and the diagnostics snapshot.
     * @note Callback-safe after resolve_all_anchors() returns.
     */
    [[nodiscard]] std::span<const DetourModKit::anchor::ResolvedAnchor> anchor_report() noexcept;

} // namespace Transmog

#endif // TRANSMOG_AOB_RESOLVER_HPP

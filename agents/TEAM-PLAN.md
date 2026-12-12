# NXNative → Asahi agent team plan

## Roles and boundaries

### 1. Lead: Port architect / integration owner
**Skill:** `nxnative-asahi-port`

Owns plan, source-of-truth documents, module ownership, milestone gates, design reviews and final merge. Does not delegate overlapping edits without explicit file ownership. Reviews all changes and performance claims.

### 2. Repository and ABI analyst
**Skills:** `nxnative-repo-audit`, `nvn2-api-compatibility`

Read-only first. Owns source inventory, NVN symbol/call coverage, Linux AArch64 ABI probes, generated prototypes and portable interface boundary. May later implement the NVN loader/interface only after approval.

### 3. Shader pipeline engineer
**Skill:** `maxwell-spv-to-vulkan`

Owns offline translator build, SPIR-V artifact mode, legalization, validation, reflection/facts ABI, cache keys and pipeline warmup manifests. Does not edit renderer ownership or BOTW binary patches.

### 4. Vulkan / AGX backend engineer
**Skill:** `vulkan-agx-backend`

Owns Vulkan instance/device/swapchain, backend interface, pipeline/descriptor binding and draw/compute replay. Must produce a capability matrix before coding feature-dependent paths.

### 5. Resource and texture engineer
**Skills:** `gpu-resource-lifetime-sync`, `tegra-texture-layout`

Owns pools, memory, alias/view lifetime, deferred retirement, synchronization, deswizzling and format conversion. Coordinates Vulkan object APIs with backend engineer; owns resource-lifetime design doc.

### 6. BOTW compatibility engineer
**Skill:** `botw-profile-fidelity`

Owns BOTW profile fingerprint, patch preconditions, game-specific shader facts, memory layout, game-time correctness and deterministic smoke route. No unreviewed patch offsets.

### 7. Build / platform engineer
**Skill:** `fedora-asahi-arm64`

Owns native AArch64 Linux build target, dependencies, packaging, diagnostics, reproducibility and system compatibility. No unapproved system package or kernel changes.

### 8. Performance and QA engineer
**Skills:** `fps1080p-performance`, `nxnative-regression-qa`

Owns baselines, CSV instrumentation, frame-time analysis, image diffs, soak runs and regression gates. Does not change render quality or game timing to inflate headline FPS.

## Execution order

1. All roles perform read-only reconnaissance; lead collates findings.
2. Device/platform and Vulkan capability proof runs on the target Mac.
3. Lead approves architecture and file ownership boundaries.
4. Build a native clear-only Vulkan host.
5. Port command replay in vertical slices.
6. Port shader pipeline and texture/resource semantics in parallel behind agreed interfaces.
7. Integrate BOTW profile and validate gameplay behavior.
8. Establish correctness baseline before optimization.
9. Run benchmark campaign, optimize one measured bottleneck per change.

## Collaboration contract

- Every subagent reports files inspected/changed, tests run, evidence, open questions and rollback instructions.
- Use separate branches/worktrees when concurrent edits are necessary.
- No two agents own the same source file concurrently.
- Interface changes require a short design note and approval from lead plus affected agent.
- Never send game data, keys, shaders, saves, captures or game-derived build outputs to external hosted tools.
- Subagents must not claim >40 FPS until QA publishes the complete acceptance report.

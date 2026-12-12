# Proposed architecture decisions (to be validated)

## A. Reuse the NVN interface and command-record layer
Keep the game-facing API implementation, object layouts, call tracking and record format as portable as possible. Separate host API calls from backend handles with typed indirection. Avoid a one-shot rewrite of the entire runtime.

## B. Replace replay, not the translator, first
The existing offline guest shader translator emits SPIR-V before converting it to MSL. Build a Vulkan path from that SPIR-V stage. Reuse the same key/facts/reflection contracts. Only add target-specific legalization after validation proves a need.

## C. Keep Metal code isolated
Maintain the existing Metal replay backend as a reference until Vulkan correctness is demonstrated. Do not add an abstraction that forces Metal and Vulkan into an unnatural lowest common denominator; express shared NVN semantics and use backend-specific execution code.

## D. Explicit Vulkan capability matrix
Every optional feature is gated by extension + feature + limits + format support + a tested runtime path. “Vulkan 1.3” alone is not a capability result.

## E. GPU completion is not CPU ownership
Use two-phase resource retirement: guest/CPU ownership eligibility and GPU completion. Destroy Vulkan resources only after both conditions are satisfied.

## F. Native memory mapping is not pointer identity
Never assume Metal's shared-buffer CPU/GPU address identity. Use Vulkan allocation, binding, mapping and queried device addresses.

## G. Timing must preserve simulation correctness
Game simulation time, render submission, presentation and audio/video clocks are distinct. Target >40 unique frames/s without accelerating gameplay.

## H. Performance optimization follows correctness
No renderer shortcuts, shader changes, format approximations, dynamic resolution or frame skipping in the primary 1080p acceptance configuration unless separately labeled and validated.

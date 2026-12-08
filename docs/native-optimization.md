# Optimizing the native manifest paths

Give each hot operation a reason to exist. Keep the work needed to produce the result, enforce its input and ownership contracts, or avoid a larger measured cost. Remove repeated work once the caller or an earlier stage has already established the same fact for the same bytes.

## Trace the work the consumer pays for

Start at the public C entry point. Follow the input through sizing, parsing, plan construction, and the final read or visit. Record the cases that exercise each branch, the call counts and bytes processed per operation, and whether the result retains the input. Profile time, peak live allocations, and retained buffers separately. A short helper can dominate when it runs once per segment. A pass eliminated from the profile may have moved into the visitor.

Build the real Release target with symbols. Use the profile or scoped counters to find the costly operation. Match its address to the same DLL and PDB, then inspect the decompilation and instructions together. Check the actual loop trip count, loads and stores, calls, branches, and runtime arithmetic. The source shows the contract. The decompiler shows likely control flow. The instructions settle whether Clang emitted the suspected work.

## Give the change a proof

For each hot operation, record what it establishes or produces, how often it runs, and where that information is used. Useful evidence for deleting or moving work includes a value already validated at its lifetime boundary, a loop-invariant decision, an existing length or offset, a preserved identical buffer, or an arithmetic identity. Find every caller and verify the invariant through windows, duplicate rows, fallbacks and malformed input. Keep validation before any arithmetic or access based on untrusted values. Keep the earliest check that covers the complete path.

Prefer one C23 change that applies to all callers with the same invariant. Avoid adding storage or speculative dispatch to save cheap operations. Rebuild and confirm that the removed operation also disappears from the relevant machine-code path. For example, a division may still be necessary for multiple parts per sequence and absent for exactly one part.

## Validate the full result

Use the same compiler, flags, input, and result contract in A and B. Verify all result fields and URL bytes before timing. Then take five alternating A/B/A measurements, with phase profiling and allocation accounting separate from the full-path timer. Retest a noisy comparison when the A/A control varies by more than 3%. Treat a slowdown above 5% in both time and thread cycles as confirmed when it repeats in two valid series. Report unresolved timing as inconclusive. Keep a change for its measured benefit or for a demonstrably redundant operation removed without a confirmed regression.

Exercise representative input families that share the changed code. For DASH this includes short and large lists, long common prefixes, independent URLs, timelines and ranges. For HLS this includes ordinary media, LL-HLS with different part counts, and delta history. Check exact-capacity and one-short buffers, ownership, and ABI exports when those paths are affected. Save the raw samples, symbols or addresses, and rejected experiments so another run can reproduce the decision.

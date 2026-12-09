You are in the **EXECUTE** phase. Apply the following patch:

**Change {{index}} of {{total}}**: {{description}}

Follow the Smart Patch workflow:
1. Read disassembly/decompilation at the target to confirm current state
2. Read current bytes at the target address (`read_bytes`) as backup — print the hex
3. Assemble and write new bytes using `execute_python`
4. NOP-pad any remaining bytes to preserve instruction alignment
5. Verify with `redecompile_function` — confirm the change is correct
6. Record the patch with `record_patch(address=..., original_hex="...", new_hex="...", description="...", verified=true)`

`record_patch` is how the save step knows what changed: without it, Discard cannot restore the original bytes.

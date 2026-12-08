// Decompile selected functions to one .c file each, plus callers/callees for context.
// Usage (headless): -postScript DecompileFunctions.java <out_dir> <addr> [<addr> ...]
// @category flatout2-re

import java.io.File;
import java.io.PrintWriter;

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class DecompileFunctions extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File outDir = new File(args[0]);
        outDir.mkdirs();
        DecompInterface decomp = new DecompInterface();
        decomp.openProgram(currentProgram);
        for (int i = 1; i < args.length; i++) {
            Address addr = toAddr(args[i]);
            Function f = getFunctionContaining(addr);
            if (f == null) {
                println("no function at " + args[i]);
                continue;
            }
            DecompileResults res = decomp.decompileFunction(f, 120, monitor);
            File out = new File(outDir, f.getEntryPoint().toString() + ".c");
            try (PrintWriter w = new PrintWriter(out, "UTF-8")) {
                w.printf("// %s @ %s, %d bytes, namespace %s%n", f.getName(), f.getEntryPoint(),
                        f.getBody().getNumAddresses(), f.getParentNamespace().getName(true));
                w.printf("// signature: %s%n", f.getPrototypeString(true, true));
                for (Function c : f.getCallingFunctions(monitor)) {
                    w.printf("// caller: %s @ %s%n", c.getName(true), c.getEntryPoint());
                }
                for (Function c : f.getCalledFunctions(monitor)) {
                    w.printf("// callee: %s @ %s%n", c.getName(true), c.getEntryPoint());
                }
                w.println(res.decompileCompleted() ? res.getDecompiledFunction().getC()
                        : "// decompilation failed: " + res.getErrorMessage());
            }
            println("decompiled " + f.getName() + " -> " + out);
        }
        decomp.dispose();
    }
}

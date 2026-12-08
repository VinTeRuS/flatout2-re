// Export every function as CSV: entry,size,is_thunk,namespace,name,referenced_source_strings
// Usage (headless): -postScript ExportFunctions.java <out.csv>
// @category flatout2-re

import java.io.PrintWriter;
import java.util.TreeSet;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.data.StringDataInstance;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

public class ExportFunctions extends GhidraScript {
    @Override
    public void run() throws Exception {
        String out = getScriptArgs()[0];
        try (PrintWriter w = new PrintWriter(out, "UTF-8")) {
            w.println("entry,size,is_thunk,namespace,name,source_files");
            for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
                if (monitor.isCancelled()) {
                    break;
                }
                TreeSet<String> sources = new TreeSet<>();
                for (Instruction ins : currentProgram.getListing().getInstructions(f.getBody(), true)) {
                    for (Reference ref : ins.getReferencesFrom()) {
                        Address to = ref.getToAddress();
                        Data d = currentProgram.getListing().getDataAt(to);
                        if (d == null || !d.hasStringValue()) {
                            continue;
                        }
                        String s = StringDataInstance.getStringDataInstance(d).getStringValue();
                        if (s != null && s.endsWith(".cpp") && s.contains("code\\")) {
                            sources.add(s.substring(s.indexOf("code\\") + 5).replace(',', '_'));
                        }
                    }
                }
                w.printf("%s,%d,%b,%s,%s,%s%n", f.getEntryPoint(), f.getBody().getNumAddresses(), f.isThunk(),
                        f.getParentNamespace().getName(true).replace(',', '_'), f.getName().replace(',', '_'),
                        String.join(";", sources));
            }
        }
        println("exported functions to " + out);
    }
}

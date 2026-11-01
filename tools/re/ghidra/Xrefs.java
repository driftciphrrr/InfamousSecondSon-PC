// args: outdir addr... : list refs to each addr (and raw 8-byte pointer hits), decompile referencing funcs
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.address.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.io.*; import java.util.*;
public class Xrefs extends GhidraScript {
    public void run() throws Exception {
        String[] a = getScriptArgs(); File out = new File(a[0]); out.mkdirs();
        DecompInterface di = new DecompInterface(); di.openProgram(currentProgram);
        Memory mem = currentProgram.getMemory();
        PrintWriter idx = new PrintWriter(new FileWriter(new File(out, "xrefs.txt"), true));
        Set<Function> done = new HashSet<>();
        for (int i = 1; i < a.length; i++) {
            Address t = toAddr(a[i]); idx.println("TARGET " + t);
            List<Address> refs = new ArrayList<>();
            for (Reference r : getReferencesTo(t)) refs.add(r.getFromAddress());
            byte[] p8 = new byte[8]; long v = t.getOffset(); for (int k = 0; k < 8; k++) p8[k] = (byte)(v >> (8*k));
            Address s = mem.getMinAddress();
            while (true) { Address h = mem.findBytes(s, p8, null, true, monitor); if (h == null) break; s = h.add(1); idx.println("  PTR " + h); }
            for (Address r : refs) {
                Function f = getFunctionContaining(r);
                idx.println("  ref " + r + " " + (f == null ? "-" : f.getName()));
                if (f != null && done.add(f)) {
                    DecompileResults res = di.decompileFunction(f, 180, monitor);
                    PrintWriter pw = new PrintWriter(new File(out, f.getEntryPoint() + ".c"));
                    pw.println(res.decompileCompleted() ? res.getDecompiledFunction().getC() : "// fail"); pw.close();
                }
            }
        }
        idx.close();
    }
}

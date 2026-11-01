// Finds defined/undefined ASCII strings, their xrefs, and decompiles the referencing functions.
// args: outdir, then strings (exact)
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class DumpStrRefs extends GhidraScript {
    public void run() throws Exception {
        String[] a = getScriptArgs();
        File out = new File(a[0]); out.mkdirs();
        DecompInterface di = new DecompInterface(); di.openProgram(currentProgram);
        Memory mem = currentProgram.getMemory();
        Set<Function> done = new HashSet<>();
        PrintWriter idx = new PrintWriter(new FileWriter(new File(out, "index.txt"), true));
        for (int i = 1; i < a.length; i++) {
            byte[] pat = (a[i] + "\0").getBytes("ASCII");
            Address start = mem.getMinAddress();
            while (true) {
                Address hit = mem.findBytes(start, pat, null, true, monitor);
                if (hit == null) break;
                start = hit.add(1);
                // must be start of a string
                byte prev = 1; try { prev = mem.getByte(hit.subtract(1)); } catch (Exception e) {}
                if (prev != 0) continue;
                idx.println("STR " + a[i] + " @ " + hit);
                List<Address> refs = new ArrayList<>();
                for (Reference r : getReferencesTo(hit)) refs.add(r.getFromAddress());
                // also raw pointer scan for 8-byte pointers to hit
                byte[] p8 = new byte[8]; long v = hit.getOffset();
                for (int k = 0; k < 8; k++) p8[k] = (byte)(v >> (8*k));
                Address s2 = mem.getMinAddress();
                while (true) { Address ph = mem.findBytes(s2, p8, null, true, monitor); if (ph == null) break; s2 = ph.add(1); idx.println("  PTR at " + ph); refs.add(ph);
                    for (Reference r : getReferencesTo(ph)) refs.add(r.getFromAddress()); }
                for (Address r : refs) {
                    Function f = getFunctionContaining(r);
                    idx.println("  ref " + r + " in " + (f == null ? "-" : f.getName() + " @ " + f.getEntryPoint()));
                    if (f != null && done.add(f)) {
                        DecompileResults res = di.decompileFunction(f, 120, monitor);
                        if (res.decompileCompleted()) {
                            PrintWriter pw = new PrintWriter(new File(out, f.getEntryPoint().toString() + ".c"));
                            pw.println("// for " + a[i]); pw.println(res.getDecompiledFunction().getC()); pw.close();
                        }
                    }
                }
            }
        }
        idx.close();
    }
}

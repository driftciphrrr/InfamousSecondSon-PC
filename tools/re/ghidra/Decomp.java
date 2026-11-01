// args: outdir addr1 addr2 ... (hex) — decompile functions containing these addresses
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.address.*;
import java.io.*;
public class Decomp extends GhidraScript {
    public void run() throws Exception {
        String[] a = getScriptArgs(); File out = new File(a[0]); out.mkdirs();
        DecompInterface di = new DecompInterface(); di.openProgram(currentProgram);
        for (int i = 1; i < a.length; i++) {
            Address ad = toAddr(a[i]); Function f = getFunctionContaining(ad);
            if (f == null) { createFunction(ad, null); f = getFunctionAt(ad); }
            if (f == null) { println("no func " + a[i]); continue; }
            DecompileResults r = di.decompileFunction(f, 180, monitor);
            PrintWriter pw = new PrintWriter(new File(out, f.getEntryPoint().toString() + ".c"));
            pw.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed " + r.getErrorMessage()); pw.close();
        }
    }
}

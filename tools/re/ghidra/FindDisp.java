// args: outdir lo hi disp1 disp2 ... : functions in [lo,hi) using all given displacements; decompile them
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.address.*;
import java.io.*; import java.util.*;
public class FindDisp extends GhidraScript {
    public void run() throws Exception {
        String[] a = getScriptArgs(); File out = new File(a[0]); out.mkdirs();
        long lo = Long.decode(a[1]), hi = Long.decode(a[2]);
        Set<Long> want = new HashSet<>(); for (int i = 3; i < a.length; i++) want.add(Long.decode(a[i]));
        DecompInterface di = new DecompInterface(); di.openProgram(currentProgram);
        PrintWriter idx = new PrintWriter(new File(out, "funcs.txt"));
        for (Function f : currentProgram.getFunctionManager().getFunctions(toAddr(lo), true)) {
            if (f.getEntryPoint().getOffset() >= hi) break;
            Set<Long> got = new HashSet<>();
            for (Instruction ins : currentProgram.getListing().getInstructions(f.getBody(), true))
                for (int o = 0; o < ins.getNumOperands(); o++)
                    for (Object ob : ins.getOpObjects(o))
                        if (ob instanceof Scalar) { long v = ((Scalar) ob).getSignedValue(); if (want.contains(v)) got.add(v); }
            if (got.size() == want.size()) {
                idx.println(f.getEntryPoint() + " " + f.getName() + " size " + f.getBody().getNumAddresses());
                DecompileResults r = di.decompileFunction(f, 120, monitor);
                PrintWriter pw = new PrintWriter(new File(out, f.getEntryPoint() + ".c"));
                pw.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "//fail"); pw.close();
            }
        }
        idx.close();
    }
}

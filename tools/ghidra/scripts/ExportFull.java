// Exporta todas las funciones descompiladas, en paralelo, ordenadas por dirección. Cada una empieza con "// ==== <dirección> <nombre>". Arg: archivo de salida.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.app.decompiler.parallel.*;
import ghidra.program.model.listing.*;
import ghidra.util.task.TaskMonitor;
import java.io.*;
import java.util.*;

public class ExportFull extends GhidraScript {
  public void run() throws Exception {
    String out = getScriptArgs()[0];
    List<Function> fs = new ArrayList<>();
    for (Function f : currentProgram.getFunctionManager().getFunctions(true)) fs.add(f);
    DecompilerCallback<String[]> cb = new DecompilerCallback<String[]>(currentProgram, di -> { di.toggleCCode(true); di.toggleSyntaxTree(true); di.setSimplificationStyle("decompile"); }) {
      public String[] process(DecompileResults r, TaskMonitor m) {
        Function f = r.getFunction();
        String c = (r.decompileCompleted() && r.getDecompiledFunction()!=null) ? r.getDecompiledFunction().getC() : null;
        if (c == null) {
          StringBuilder b = new StringBuilder("// (no se pudo descompilar: " + String.valueOf(r.getErrorMessage()).trim().replace('\n',' ') + ")\n// Desensamblado de respaldo:\n");
          for (Instruction i : currentProgram.getListing().getInstructions(f.getBody(), true)) b.append("//   ").append(i.getAddress()).append("  ").append(i.toString()).append("\n");
          return new String[]{ f.getEntryPoint().toString(), "// ==== " + f.getEntryPoint() + " " + f.getName(), null, b.toString() };
        }
        return new String[]{ f.getEntryPoint().toString(), "// ==== " + f.getEntryPoint() + " " + f.getName(), c };
      }
    };
    cb.setTimeout(180);
    List<String[]> res = ParallelDecompiler.decompileFunctions(cb, fs, monitor);
    cb.dispose();
    // Orden numérico: funcion.py busca por bisección.
    res.sort((x, y) -> Long.compareUnsigned(Long.parseUnsignedLong(x[0],16), Long.parseUnsignedLong(y[0],16)));
    int fail = 0;
    try (PrintWriter w = new PrintWriter(new BufferedWriter(new OutputStreamWriter(new FileOutputStream(out), "UTF-8")))) {
      for (String[] x : res) { w.println(x[1]); if (x[2] != null) w.println(x[2]); else { w.print(x[3]); fail++; } }
    }
    println("exported " + res.size() + " of " + fs.size() + " failed " + fail);
  }
}

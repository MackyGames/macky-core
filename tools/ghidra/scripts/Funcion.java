// Solo lectura: ficha de la función que contiene una dirección. Args: <archivo de salida> <hex>.
// Salida TSV (func, caller, callee, string, import) y después "@@C" con el decompilado. Lo lee tools/macky_cli/funcion.py.
import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;
public class Funcion extends GhidraScript {
  String esc(String s) { return s.replace("\\", "\\\\").replace("\t", "\\t").replace("\n", "\\n").replace("\r", "\\r"); }
  public void run() throws Exception {
    String[] a = getScriptArgs();
    Address x = toAddr(Long.parseUnsignedLong(a[1].replaceFirst("^0[xX]", ""), 16));
    FunctionManager FM = currentProgram.getFunctionManager(); SymbolTable ST = currentProgram.getSymbolTable();
    ReferenceManager R = currentProgram.getReferenceManager(); Listing L = currentProgram.getListing();
    try (PrintWriter w = new PrintWriter(a[0], "UTF-8")) {
      Function f = FM.getFunctionContaining(x);
      if (f == null) return;
      String ns = f.getParentNamespace().isGlobal() ? "" : f.getParentNamespace().getName(true);
      w.println("func\t" + f.getEntryPoint() + "\t" + esc(f.getName()) + "\t" + esc(ns) + "\t" + f.getBody().getNumAddresses() + "\t" + (f.isThunk() ? 1 : 0));
      for (Reference r : R.getReferencesTo(f.getEntryPoint())) {
        Function g = FM.getFunctionContaining(r.getFromAddress());
        if (g == null || g.equals(f) && !r.getReferenceType().isCall()) continue;
        if (r.getReferenceType().isCall() || r.getReferenceType().isJump()) w.println("caller\t" + g.getEntryPoint() + "\t" + esc(g.getName()) + "\t" + r.getFromAddress());
      }
      for (Instruction i : L.getInstructions(f.getBody(), true)) for (Reference r : i.getReferencesFrom()) {
        Address t = r.getToAddress();
        if (t.isExternalAddress()) { imp(w, ST, t, i); continue; }
        Function g = FM.getFunctionAt(t);
        if (g != null && !g.equals(f) && (r.getReferenceType().isCall() || r.getReferenceType().isJump())) w.println("callee\t" + g.getEntryPoint() + "\t" + esc(g.getName()) + "\t" + i.getAddress());
        Data d = L.getDataAt(t);
        if (d == null) continue;
        if (d.isPointer()) for (Reference q : R.getReferencesFrom(t)) if (q.getToAddress().isExternalAddress()) imp(w, ST, q.getToAddress(), i);
        String tn = d.getDataType().getName().toLowerCase();
        if ((tn.contains("string") || tn.contains("unicode")) && d.getValue() != null) w.println("string\t" + t + "\t" + esc(d.getValue().toString()) + "\t" + i.getAddress());
      }
      DecompInterface di = new DecompInterface(); di.openProgram(currentProgram);
      DecompileResults r = di.decompileFunction(f, 120, monitor);
      w.println("@@C");
      w.print(r.decompileCompleted() && r.getDecompiledFunction() != null ? r.getDecompiledFunction().getC() : "// no se pudo decompilar: " + r.getErrorMessage());
      di.dispose();
    }
  }
  void imp(PrintWriter w, SymbolTable ST, Address t, Instruction i) {
    Symbol s = ST.getPrimarySymbol(t);
    if (s != null) w.println("import\t" + esc(s.getName()) + "\t" + i.getAddress());
  }
}

// Read-only: vuelca TSV (funciones, rangos, llamadas, strings+refs, imports+refs, vtables) a un directorio. Arg: dir de salida.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.program.model.mem.*;
import java.io.*;
import java.util.*;
public class ExportXrefs extends GhidraScript {
  PrintWriter pw(String d, String n) throws Exception { return new PrintWriter(new BufferedWriter(new OutputStreamWriter(new FileOutputStream(d + "/" + n), "UTF-8"))); }
  String esc(String s) { return s.replace("\\","\\\\").replace("\t","\\t").replace("\n","\\n").replace("\r","\\r"); }
  long ptr(Memory M, Address p, int ps) throws Exception { return ps == 8 ? M.getLong(p) : M.getInt(p) & 0xffffffffL; }
  public void run() throws Exception {
    String d = getScriptArgs()[0];
    Listing L = currentProgram.getListing(); FunctionManager FM = currentProgram.getFunctionManager(); ReferenceManager R = currentProgram.getReferenceManager();
    SymbolTable ST = currentProgram.getSymbolTable(); Memory M = currentProgram.getMemory();
    try (PrintWriter f = pw(d,"functions.tsv"); PrintWriter c = pw(d,"calls.tsv"); PrintWriter rg = pw(d,"ranges.tsv"); PrintWriter ir = pw(d,"import_refs.tsv")) {
      for (Function fn : FM.getFunctions(true)) {
        String ns = fn.getParentNamespace().isGlobal() ? "" : fn.getParentNamespace().getName(true);
        f.println(fn.getEntryPoint() + "\t" + esc(fn.getName()) + "\t" + esc(ns) + "\t" + fn.getBody().getNumAddresses() + "\t" + (fn.isThunk()?1:0));
        // Rangos reales del cuerpo (fin incluido): un cuerpo puede tener huecos y size solo suma bytes.
        for (AddressRange q : fn.getBody()) rg.println(fn.getEntryPoint() + "\t" + q.getMinAddress() + "\t" + q.getMaxAddress());
        for (Instruction i : L.getInstructions(fn.getBody(), true)) {
          for (Reference r : i.getReferencesFrom()) {
            Address t = r.getToAddress();
            if (r.getReferenceType().isCall() || (r.getReferenceType().isJump() && !r.getReferenceType().isComputed() && FM.getFunctionAt(t)!=null && !FM.getFunctionAt(t).equals(fn))) {
              if (t.isExternalAddress()) { Symbol s = ST.getPrimarySymbol(t); ir.println((s==null?t.toString():esc(s.getName())) + "\t" + fn.getEntryPoint() + "\t" + i.getAddress()); continue; }
              Function g = FM.getFunctionAt(t);
              if (g != null) c.println(fn.getEntryPoint() + "\t" + g.getEntryPoint() + "\t" + i.getAddress());
              else { Symbol s = ST.getPrimarySymbol(t); if (s != null && s.getSource()!=SourceType.DEFAULT && !M.contains(t)) ir.println(esc(s.getName()) + "\t" + fn.getEntryPoint() + "\t" + i.getAddress()); }
            } else if (r.getReferenceType().isData() || r.getReferenceType().isIndirect()) {
              Symbol s = ST.getPrimarySymbol(t);
              if (t.isExternalAddress() && s != null) ir.println(esc(s.getName()) + "\t" + fn.getEntryPoint() + "\t" + i.getAddress());
              else if (s != null && s.getSource()!=SourceType.DEFAULT && (s.getSymbolType()==SymbolType.LABEL||s.getSymbolType()==SymbolType.FUNCTION)) {
                // IAT: puntero a import
                Data dd = L.getDataAt(t);
                if (dd != null && dd.isPointer()) { Reference[] rr = R.getReferencesFrom(t); for (Reference q : rr) if (q.getToAddress().isExternalAddress()) { Symbol es = ST.getPrimarySymbol(q.getToAddress()); if (es!=null) ir.println(esc(es.getName()) + "\t" + fn.getEntryPoint() + "\t" + i.getAddress()); } }
              }
            }
          }
        }
      }
    }
    // strings definidos
    try (PrintWriter s = pw(d,"strings.tsv"); PrintWriter sr = pw(d,"string_refs.tsv")) {
      for (Data dt : L.getDefinedData(true)) {
        String tn = dt.getDataType().getName().toLowerCase();
        if (!(tn.contains("string") || tn.equals("unicode") || tn.equals("unicode32"))) continue;
        Object v = dt.getValue(); if (v == null) continue;
        String str = v.toString(); if (str.length() < 3) continue;
        s.println(dt.getAddress() + "\t" + (tn.contains("unicode")?"w":"a") + "\t" + esc(str));
        for (Reference r : R.getReferencesTo(dt.getAddress())) {
          Function fn = FM.getFunctionContaining(r.getFromAddress());
          sr.println(dt.getAddress() + "\t" + (fn==null?"":fn.getEntryPoint().toString()) + "\t" + r.getFromAddress());
        }
      }
    }
    int ps = currentProgram.getDefaultPointerSize();
    // vtables: corridas de >=2 punteros consecutivos a entradas de función en .rdata/.data; clase por RTTI MSVC ([vt-puntero] -> COL -> TypeDescriptor) si existe, si no vt_<dir>
    try (PrintWriter v = pw(d,"vtables.tsv")) {
      for (MemoryBlock b : M.getBlocks()) {
        String bn = b.getName(); if (!(bn.equals(".rdata") || bn.equals(".data") || bn.equals(".rodata")) || !b.isInitialized()) continue;
        long n = b.getSize() / ps; boolean inRun = false; Address start = null; int slot = 0; String cls = null;
        for (long k = 0; k <= n; k++) {
          Address p = b.getStart().add((long)ps*k); Function g = null;
          if (k < n) { try { g = FM.getFunctionAt(toAddr(ptr(M, p, ps))); } catch (Exception x) { g = null; } }
          if (g != null) {
            if (!inRun) {
              inRun = true; start = p; slot = 0; cls = "vt_" + p;
              try {
                long col = ptr(M, p.subtract(ps), ps); Address ca = toAddr(col);
                if (M.contains(ca)) { long td = M.getInt(ca.add(12)) & 0xffffffffL; if (ps == 8) td += currentProgram.getImageBase().getOffset(); Address ta = toAddr(td + 2L*ps);  // en x64 el COL guarda RVA
                  if (M.contains(ta)) { StringBuilder sb = new StringBuilder(); for (int q = 0; q < 120; q++) { int c = M.getByte(ta.add(q)) & 0xff; if (c == 0) break; sb.append((char) c); }
                    String nm = sb.toString(); if (nm.startsWith(".?A")) cls = nm; } }
              } catch (Exception x) { }
            }
            v.println(esc(cls) + "\t" + start + "\t" + slot + "\t" + g.getEntryPoint() + "\t" + esc(g.getName())); slot++;
          } else if (inRun) {
            inRun = false;
          }
        }
      }
    }
    println("xrefs exportados");
  }
}

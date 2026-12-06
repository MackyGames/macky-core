// Read-only: cobertura de bytes ejecutables por funciones; clasifica lo que queda fuera. Arg: archivo de salida.
import ghidra.app.script.GhidraScript;
import ghidra.app.util.PseudoDisassembler;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import java.io.*;
import java.util.*;
public class Coverage extends GhidraScript {
  // Dirección o null si el valor no cabe en el espacio (frecuente al leer 8 bytes de basura).
  Address dir(long v) { try { return toAddr(v); } catch (Exception e) { return null; } }
  public void run() throws Exception {
    Listing L = currentProgram.getListing(); Memory M = currentProgram.getMemory(); FunctionManager FM = currentProgram.getFunctionManager();
    PseudoDisassembler PD = new PseudoDisassembler(currentProgram);
    int ps = currentProgram.getDefaultPointerSize();
    AddressSet exec = new AddressSet();
    for (MemoryBlock b : M.getBlocks()) if (b.isExecute() && b.isInitialized()) exec.add(b.getStart(), b.getEnd());
    AddressSet inFn = new AddressSet(); for (Function f : FM.getFunctions(true)) inFn.add(f.getBody());
    AddressSet out = exec.subtract(inFn);
    long tot = exec.getNumAddresses(), cov = exec.intersect(inFn).getNumAddresses();
    if (tot == 0) { println("sin bytes ejecutables"); return; }
    println("functions " + FM.getFunctionCount() + " execBytes " + tot + " inFn " + cov + String.format(" pct %.3f", 100.0*cov/tot));
    Map<String,long[]> cat = new TreeMap<>();
    try (PrintWriter w = new PrintWriter(new FileWriter(getScriptArgs()[0]))) {
      for (AddressRange r : out) {
        long n = r.getLength(); byte[] b = new byte[(int)n]; M.getBytes(r.getMinAddress(), b);
        int pad=0; for (byte x : b) { int v=x&0xff; if (v==0xcc||v==0x90||v==0x00) pad++; }
        long inst=0, data=0, ptrs=0; String dtypes="";
        for (CodeUnit cu : L.getCodeUnits(new AddressSet(r), true)) {
          if (cu instanceof Instruction) inst += cu.getLength();
          else if (((Data)cu).isDefined()) { data += cu.getLength(); String t=((Data)cu).getDataType().getName(); if (!dtypes.contains(t)) dtypes += t+" "; }
        }
        for (int k=0;k+ps<=n;k+=ps){ long v=0; for (int q=0;q<ps;q++) v|=(b[k+q]&0xffL)<<(8*q); Address q0 = dir(v); if (q0 != null && exec.contains(q0)) ptrs++; }
        String c;
        if (pad == n) c = "relleno";
        else if (inst > 0) c = "instrucciones-sin-funcion";
        else if (data == n) c = "datos-definidos";
        else if (ptrs*ps >= n*3/4 && n>=8) c = "tabla-de-punteros-indefinida";
        else if (data > 0) c = "datos-mixtos";
        else if (n - pad <= 3) c = "relleno-con-basura(<=3B)";
        else c = "indefinido";
        long[] a = cat.computeIfAbsent(c, k -> new long[2]); a[0]++; a[1]+=n;
        if (!c.equals("relleno") && !c.startsWith("relleno-con")) {
          Address s = r.getMinAddress();
          Address skip = s; while (skip.compareTo(r.getMaxAddress())<0 && ((M.getByte(skip)&0xff)==0xcc||(M.getByte(skip)&0xff)==0x90||(M.getByte(skip)&0xff)==0)) skip=skip.add(1);
          String valid = PD.isValidSubroutine(skip, false) ? "codigo-valido" : "no-codigo";
          Function prev = null; { FunctionIterator fi = FM.getFunctions(s, false); if (fi.hasNext()) prev = fi.next(); }
          w.println(s + " " + n + " " + c + " pad=" + pad + " data=" + data + " [" + dtypes.trim() + "] " + valid + " prevFn=" + (prev==null?"-":prev.getEntryPoint()));
        }
      }
    }
    for (Map.Entry<String,long[]> e : cat.entrySet()) println("cat " + e.getKey() + " ranges " + e.getValue()[0] + " bytes " + e.getValue()[1]);
  }
}

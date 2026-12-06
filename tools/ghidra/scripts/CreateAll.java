// Crea funciones en todo el código ejecutable sin función (se corre sobre una copia del proyecto; modifica).
// Arg opcional: lenient (segunda pasada, heurística laxa). Las tablas de switch propias son de x86 de 32 bits;
// en x64 las resuelve Ghidra y aquí solo se siembran punteros y código huérfano.
// Fases: tablas de switch -> semillas (refs, punteros, inmediatos) -> heurística -> funciones -> analyzeAll -> repetir -> huérfanos.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.util.PseudoDisassembler;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import ghidra.program.model.pcode.JumpTable;
import ghidra.program.model.data.*;
import java.util.*;
import java.util.regex.*;

public class CreateAll extends GhidraScript {
  AddressSet exec = new AddressSet();
  Listing L; Memory M; ReferenceManager R; FunctionManager FM; PseudoDisassembler PD;
  Set<Address> seeds = new TreeSet<>();       // inicios por puntero/dato/heurística (candidatos a función)
  Map<Address, List<Address>> switches = new LinkedHashMap<>();
  Set<Address> caseTargets = new HashSet<>();
  int nSwitch=0, nSwitchEntries=0, nPtrSeeds=0, nRefSeeds=0, nHeur=0, nClear=0;
  Pattern JT = Pattern.compile("JMP dword ptr \\[(\\w+)\\*0x4 \\+ 0x([0-9a-f]+)\\]");
  Pattern BT = Pattern.compile("MOV(ZX)? (\\w+),byte ptr \\[(\\w+) \\+ 0x([0-9a-f]+)\\]");
  Pattern CMP = Pattern.compile("CMP (\\w+),0x([0-9a-f]+)");

  boolean inExec(long v) { try { return exec.contains(toAddr(v)); } catch (Exception e) { return false; } }
  int u32(Address a) throws Exception { return M.getInt(a); }

  public void run() throws Exception {
    L = currentProgram.getListing(); M = currentProgram.getMemory(); R = currentProgram.getReferenceManager();
    FM = currentProgram.getFunctionManager(); PD = new PseudoDisassembler(currentProgram);
    for (MemoryBlock b : M.getBlocks()) if (b.isExecute() && b.isInitialized()) exec.add(b.getStart(), b.getEnd());
    println("start functions " + FM.getFunctionCount());
    try { setAnalysisOption(currentProgram, "Non-Returning Functions - Discovered", "false"); println("noret discovery off"); } catch (Exception x) { println("no option: " + x); }
    fixNoReturn();
    if (getScriptArgs().length > 0 && getScriptArgs()[0].equals("lenient")) {
      for (int k=0;k<10;k++){ int n = lenient(); for (int j=0;j<6;j++){ if (resolveSwitches()+seedRefs()+callFallthrough()==0) break; } makeFunctions(); orphans(); applyOverrides(); if (n==0) break; }
      println("switch tables "+nSwitch+" lenient "+nLen+" end functions " + FM.getFunctionCount());
      return;
    }
    for (int round = 1; round <= 2; round++) {
      for (int k = 0; k < 6; k++) { int s = resolveSwitches(); int d = seedRefs() + callFallthrough(); println("r"+round+"."+k+" switches+"+s+" seeds+"+d); if (s+d==0) break; }
      if (round == 1) { seedPointers(); for (int k=0;k<4;k++){ if (resolveSwitches()+seedRefs()+callFallthrough()==0) break; } }
      heuristic();
      for (int k=0;k<4;k++){ if (resolveSwitches()+seedRefs()+callFallthrough()==0) break; }
      makeFunctions();
      applyOverrides();
      println("round "+round+" functions "+FM.getFunctionCount());
      if (round == 1) { println("analyzeAll..."); analyzeAll(currentProgram); println("analyzeAll done, functions "+FM.getFunctionCount()); fixNoReturn(); }
    }
    orphans();
    applyOverrides();
    println("switch tables "+nSwitch+" entries "+nSwitchEntries+" ptrSeeds "+nPtrSeeds+" refSeeds "+nRefSeeds+" heur "+nHeur+" cleared "+nClear);
    println("end functions " + FM.getFunctionCount());
  }

  // ---------- switch ----------
  int resolveSwitches() throws Exception {
    int found = 0;
    if (currentProgram.getDefaultPointerSize() != 4) return 0;
    List<Instruction> js = new ArrayList<>();
    for (Instruction i : L.getInstructions(exec, true)) if (i.getMnemonicString().equals("JMP") && i.getFlowType().isComputed()) js.add(i);
    for (Instruction ins : js) {
      Matcher m = JT.matcher(ins.toString()); if (!m.find()) continue;
      boolean has = false;
      for (Reference r : ins.getReferencesFrom()) if (r.getReferenceType().isComputed() && r.getReferenceType().isJump()) has = true;
      if (has) continue;   // ya resuelto por Ghidra
      String reg = m.group(1); Address tab = toAddr(Long.parseLong(m.group(2),16));
      if (!M.contains(tab)) continue;
      // buscar CMP / tabla de bytes hacia atrás
      int n = -1; Address btab = null; int bn = -1; String cmpReg = reg;
      Instruction p = ins.getPrevious();
      for (int k = 0; k < 10 && p != null; k++, p = p.getPrevious()) {
        String t = p.toString();
        Matcher b = BT.matcher(t);
        if (btab == null && b.find() && (b.group(2).equals(reg) || b.group(2).equals(low8(reg)))) { btab = toAddr(Long.parseLong(b.group(4),16)); cmpReg = b.group(3); continue; }
        Matcher c = CMP.matcher(t);
        if (c.find() && c.group(1).equals(cmpReg)) { n = (int)Long.parseLong(c.group(2),16) + 1; break; }
      }
      if (btab != null) {
        if (n <= 0 || n > 4096) continue;
        bn = n; int mx = 0;
        for (int k=0;k<bn;k++) mx = Math.max(mx, M.getByte(btab.add(k)) & 0xff);
        n = mx + 1;
      }
      if (n <= 0 || n > 4096) { // sin límite: leer mientras apunten a código cercano
        n = 0;
        while (n < 512) { long v = u32(tab.add(4L*n)) & 0xffffffffL; if (!inExec(v) || Math.abs(v - ins.getAddress().getOffset()) > 0x40000) break; if (n>0 && hasStartRef(tab.add(4L*n))) break; n++; }
      }
      List<Address> tg = new ArrayList<>();
      for (int k=0;k<n;k++){ long v = u32(tab.add(4L*k)) & 0xffffffffL; if (!inExec(v)) { n = k; break; } tg.add(toAddr(v)); }
      if (tg.isEmpty()) continue;
      // definir tabla como punteros
      if (!defineArray(tab, 4*n, true)) { println("tabla en conflicto " + tab + " desde " + ins.getAddress()); }
      if (btab != null) defineArray(btab, bn, false);
      LinkedHashSet<Address> uniq = new LinkedHashSet<>(tg);
      for (Address t : uniq) {
        R.addMemoryReference(ins.getAddress(), t, RefType.COMPUTED_JUMP, SourceType.ANALYSIS, CodeUnit.MNEMONIC);
        caseTargets.add(t);
        if (L.getInstructionAt(t) == null) disassemble(t);
      }
      switches.put(ins.getAddress(), new ArrayList<>(uniq));
      nSwitch++; nSwitchEntries += n; found++;
    }
    return found;
  }
  String low8(String r){ switch(r){case "EAX":return "AL";case "EBX":return "BL";case "ECX":return "CL";case "EDX":return "DL";} return r; }
  boolean hasStartRef(Address a){ for (Reference r : R.getReferencesTo(a)) return true; return false; }

  boolean defineArray(Address a, int len, boolean dw) throws Exception {
    Address e = a.add(len-1);
    for (CodeUnit cu : L.getCodeUnits(new AddressSet(a, e), true)) {
      if (cu instanceof Instruction) { if (FM.getFunctionContaining(cu.getAddress()) != null) return false; }
    }
    // borrar lo que haya (instrucciones falsas fuera de función o datos indefinidos)
    for (CodeUnit cu : L.getCodeUnits(new AddressSet(a, e), true)) if (cu instanceof Instruction || ((Data)cu).isDefined()) nClear++;
    L.clearCodeUnits(a, e, false);
    if (dw) { for (int k=0;k<len;k+=4) L.createData(a.add(k), new PointerDataType()); }
    else L.createData(a, new ArrayDataType(ByteDataType.dataType, len, 1));
    return true;
  }

  void applyOverrides() throws Exception {
    for (Map.Entry<Address,List<Address>> e : switches.entrySet()) {
      Function f = FM.getFunctionContaining(e.getKey());
      if (f == null) continue;
      try {
        new JumpTable(e.getKey(), new ArrayList<>(e.getValue()), true, 0).writeOverride(f);
      } catch (Exception x) { }
      CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
    }
  }

  // funciones marcadas sin retorno que sí tienen RET (p. ej. __EH_prolog de MSVC, que vuelve con PUSH EAX; RET)
  void fixNoReturn() throws Exception {
    int n = 0;
    for (Function f : FM.getFunctions(true)) {
      if (!f.hasNoReturn()) continue;
      boolean ret = false;
      for (Instruction i : L.getInstructions(f.getBody(), true)) if (i.getFlowType().isTerminal() && i.getMnemonicString().startsWith("RET")) { ret = true; break; }
      if (ret) { f.setNoReturn(false); n++; println("noreturn quitado: " + f.getEntryPoint()); }
    }
    println("fixNoReturn " + n);
  }
  // desensambla lo que sigue a un CALL a función que retorna, si quedó indefinido
  int callFallthrough() throws Exception {
    List<Address> todo = new ArrayList<>();
    for (Instruction i : L.getInstructions(exec, true)) {
      if (!i.getFlowType().isCall()) continue;
      Address nx = i.getMaxAddress().add(1);
      if (!exec.contains(nx) || L.getInstructionAt(nx) != null) continue;
      boolean noret = false;
      for (Address t : i.getFlows()) { Function f = FM.getFunctionAt(t); if (f != null && f.hasNoReturn()) noret = true; }
      if (noret) continue;
      if (i.getFlowOverride() == FlowOverride.CALL_RETURN) continue;
      Data d = L.getDataAt(nx); if (d != null && d.isDefined()) continue;
      todo.add(nx);
    }
    int n = 0; for (Address a : todo) if (L.getInstructionAt(a)==null && disassemble(a)) n++;
    if (n>0) println("call fallthrough +" + n);
    return n;
  }

  // ---------- semillas por referencias existentes ----------
  int seedRefs() throws Exception {
    int n = 0;
    AddressIterator it = R.getReferenceDestinationIterator(exec, true);
    List<Address> todo = new ArrayList<>();
    while (it.hasNext()) { Address a = it.next();
      if (L.getInstructionAt(a) != null) continue;
      CodeUnit cu = L.getCodeUnitContaining(a);
      if (cu instanceof Instruction) continue;            // referencia al medio de una instrucción
      if (cu instanceof Data && ((Data)cu).isDefined()) continue; // tabla/dato ya definido
      boolean flow=false, data=false;
      for (Reference r : R.getReferencesTo(a)) { if (r.getReferenceType().isFlow()) flow=true; else data=true; }
      if (flow) { todo.add(a); continue; }
      if (data && PD.isValidSubroutine(a, false)) { todo.add(a); seeds.add(a); }
    }
    for (Address a : todo) { if (L.getInstructionAt(a)==null && disassemble(a)) { n++; nRefSeeds++; } }
    return n;
  }

  // ---------- punteros crudos en secciones de datos ----------
  void seedPointers() throws Exception {
    int n=0;
    for (MemoryBlock b : M.getBlocks()) {
      if (b.isExecute() || !b.isInitialized() || b.getName().equals("Headers") || b.getName().equals("tdb")) continue;
      long sz = b.getSize(); int ps = currentProgram.getDefaultPointerSize();
      for (long o = 0; o + ps <= sz; o += ps) {
        Address p = b.getStart().add(o);
        long v = ps == 8 ? M.getLong(p) : u32(p) & 0xffffffffL;
        if (!inExec(v)) continue;
        Address t = toAddr(v);
        if (L.getInstructionAt(t) != null) { if (FM.getFunctionContaining(t)==null || !FM.getFunctionContaining(t).getEntryPoint().equals(t)) seeds.add(t); continue; }
        CodeUnit cu = L.getCodeUnitContaining(t);
        if (cu instanceof Instruction || (cu instanceof Data && ((Data)cu).isDefined())) continue;
        if (PD.isValidSubroutine(t, false)) { if (disassemble(t)) { seeds.add(t); n++; } }
      }
    }
    nPtrSeeds += n; println("pointer seeds " + n);
  }

  // ---------- heurística: bloques indefinidos tras relleno ----------
  void heuristic() throws Exception {
    int n = 0;
    for (int pass=0; pass<20; pass++) {
      int got = 0;
      AddressSetView und = L.getUndefinedRanges(exec, true, monitor);
      for (AddressRange r : und) {
        Address a = r.getMinAddress();
        // saltar relleno
        while (a.compareTo(r.getMaxAddress()) <= 0) { int b = M.getByte(a) & 0xff; if (b==0xcc||b==0x90||b==0x00) a = a.add(1); else break; }
        if (a.compareTo(r.getMaxAddress()) > 0) continue;
        if (PD.isValidSubroutine(a, false)) { if (disassemble(a)) { seeds.add(a); got++; } }
      }
      n += got; if (got == 0) break;
      for (int k=0;k<4;k++){ if (resolveSwitches()+seedRefs()+callFallthrough()==0) break; }
    }
    nHeur += n; println("heuristic seeds " + n);
  }

  int nLen = 0;
  // heurística laxa: tras relleno, si 12 instrucciones seguidas decodifican bien (o llegan a RET/JMP), es código
  int lenient() throws Exception {
    int got = 0;
    AddressSetView und = L.getUndefinedRanges(exec, true, monitor);
    List<Address> todo = new ArrayList<>();
    for (AddressRange r : und) {
      Address a = r.getMinAddress();
      while (a.compareTo(r.getMaxAddress()) <= 0) { int b = M.getByte(a) & 0xff; if (b==0xcc||b==0x90||b==0x00) a = a.add(1); else break; }
      if (a.compareTo(r.getMaxAddress()) > 0 || r.getMaxAddress().subtract(a) < 3) continue;
      long span = r.getMaxAddress().subtract(a);
      for (long off = 0; off <= span; off++) {
        Address st = a.add(off);
        Address x = st; boolean ok = true; int k; int real = 0;
        for (k = 0; k < 12; k++) {
          if (!exec.contains(x) || L.getCodeUnitContaining(x) instanceof Instruction) break;
          Data dd = L.getDataContaining(x); if (dd != null && dd.isDefined()) { ok = false; break; }
          Instruction pi = null; try { pi = PD.disassemble(x); } catch (Exception e) { pi = null; }
          if (pi == null) { ok = false; break; }
          real++;
          if (pi.getFlowType().isTerminal() || (pi.getFlowType().isJump() && !pi.getFlowType().isConditional())) { k = 99; break; }
          x = pi.getMaxAddress().add(1);
        }
        if (ok && (off == 0 ? (k >= 6 || real >= 1) : (k == 99 ? real >= 4 : k >= 12))) { todo.add(st); off = x.subtract(a); }
      }
    }
    for (Address a : todo) if (L.getInstructionAt(a)==null && disassemble(a)) { seeds.add(a); got++; }
    nLen += got; println("lenient seeds " + got);
    return got;
  }

  // ---------- crear funciones ----------
  void makeFunctions() throws Exception {
    int c=0, s=0, f=0;
    // 1) destinos de CALL
    List<Address> calls = new ArrayList<>();
    for (Instruction i : L.getInstructions(exec, true)) for (Reference r : i.getReferencesFrom()) if (r.getReferenceType().isCall()) calls.add(r.getToAddress());
    for (Address a : calls) if (exec.contains(a) && L.getInstructionAt(a)!=null && FM.getFunctionAt(a)==null) { if (FM.getFunctionContaining(a)==null) { if (createFunction(a,null)!=null) c++; else f++; } }
    // 2) semillas que no son destino de salto
    for (Address a : seeds) {
      if (L.getInstructionAt(a)==null || FM.getFunctionContaining(a)!=null) continue;
      boolean jumped=false; for (Reference r : R.getReferencesTo(a)) if (r.getReferenceType().isJump()) jumped=true;
      if (jumped || caseTargets.contains(a)) continue;
      if (createFunction(a,null)!=null) s++; else f++;
    }
    println("functions from calls "+c+" from seeds "+s+" failed "+f);
  }

  // ---------- código huérfano ----------
  void orphans() throws Exception {
    for (int pass=0; pass<40; pass++) {
      List<Address> heads = new ArrayList<>();
      Address prevEnd = null;
      for (Instruction i : L.getInstructions(exec, true)) {
        if (FM.getFunctionContaining(i.getAddress()) != null) { prevEnd=null; continue; }
        if (prevEnd == null || !prevEnd.add(1).equals(i.getAddress())) heads.add(i.getAddress());
        prevEnd = i.getMaxAddress();
      }
      int fixed=0, made=0, fail=0;
      Set<Function> fix = new HashSet<>();
      for (Address h : heads) for (Reference r : R.getReferencesTo(h)) if (r.getReferenceType().isJump()) { Function f = FM.getFunctionContaining(r.getFromAddress()); if (f!=null) fix.add(f); }
      for (Function f : fix) CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
      for (Address h : heads) {
        if (FM.getFunctionContaining(h) != null) { fixed++; continue; }
        if (createFunction(h, null) != null) made++; else fail++;
      }
      println("orphans pass "+pass+" heads "+heads.size()+" absorbed "+fixed+" new "+made+" failed "+fail);
      if (made == 0) break;
    }
  }
}

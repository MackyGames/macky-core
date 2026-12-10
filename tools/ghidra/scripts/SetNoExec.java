// Removes the execute permission from blocks so auto-analysis ignores a protection VM (SecuROM, etc.).
// Args: from=0x<address> and/or sections=A,B (the old desde=/secciones= spellings are still accepted).
import ghidra.app.script.GhidraScript;
import ghidra.program.model.mem.*;
import java.util.*;
public class SetNoExec extends GhidraScript {
  public void run() throws Exception {
    Long from = null; Set<String> names = new LinkedHashSet<>();
    for (String a : getScriptArgs()) {
      String v = a.substring(a.indexOf('=') + 1);
      if (a.startsWith("from=") || a.startsWith("desde=")) from = Long.parseUnsignedLong(v.replaceFirst("^0[xX]", ""), 16);
      else if (a.startsWith("sections=") || a.startsWith("secciones=")) names.addAll(Arrays.asList(v.split(",")));
      else throw new IllegalArgumentException("unknown argument: " + a);
    }
    Set<String> seen = new HashSet<>(); int n = 0;
    for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
      seen.add(b.getName());
      boolean byAddr = from != null && Long.compareUnsigned(b.getStart().getOffset(), from) >= 0;
      if ((byAddr || names.contains(b.getName())) && b.isExecute()) { b.setExecute(false); n++; println("noexec " + b.getName() + " " + b.getStart()); }
    }
    for (String x : names) if (!seen.contains(x)) println("WARNING: no section named " + x);
    println("blocks without execute: " + n);
  }
}

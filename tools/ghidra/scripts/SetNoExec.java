// Quita el permiso de ejecución a bloques para que el autoanálisis ignore una VM de protección (SecuROM, etc.).
// Args: desde=0x<dirección> y/o secciones=A,B
import ghidra.app.script.GhidraScript;
import ghidra.program.model.mem.*;
import java.util.*;
public class SetNoExec extends GhidraScript {
  public void run() throws Exception {
    Long desde = null; Set<String> nombres = new LinkedHashSet<>();
    for (String a : getScriptArgs()) {
      if (a.startsWith("desde=")) desde = Long.parseUnsignedLong(a.substring(6).replaceFirst("^0[xX]", ""), 16);
      else if (a.startsWith("secciones=")) nombres.addAll(Arrays.asList(a.substring(10).split(",")));
      else throw new IllegalArgumentException("argumento desconocido: " + a);
    }
    Set<String> vistos = new HashSet<>(); int n = 0;
    for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
      vistos.add(b.getName());
      boolean porDir = desde != null && Long.compareUnsigned(b.getStart().getOffset(), desde) >= 0;
      if ((porDir || nombres.contains(b.getName())) && b.isExecute()) { b.setExecute(false); n++; println("noexec " + b.getName() + " " + b.getStart()); }
    }
    for (String x : nombres) if (!vistos.contains(x)) println("AVISO: no existe la sección " + x);
    println("bloques sin ejecución: " + n);
  }
}

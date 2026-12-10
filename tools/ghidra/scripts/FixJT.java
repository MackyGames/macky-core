// Writes switch overrides for indirect JMPs with COMPUTED_JUMP refs in the listed functions.
// Arg: "all" or a file with one hex function address per line.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.program.model.pcode.JumpTable;
import java.nio.file.*;
import java.util.*;
public class FixJT extends GhidraScript {
  public void run() throws Exception {
    int w=0, noref=0;
    List<String> lines = new ArrayList<>();
    if (getScriptArgs()[0].equals("all")) { for (Function ff : currentProgram.getFunctionManager().getFunctions(true)) lines.add(ff.getEntryPoint().toString()); } else lines = Files.readAllLines(Paths.get(getScriptArgs()[0]));
    for (String l : lines) {
      Function f = getFunctionAt(toAddr(Long.parseUnsignedLong(l.trim(),16))); if (f==null) continue;
      for (Instruction i : currentProgram.getListing().getInstructions(f.getBody(), true)) {
        if (!i.getFlowType().isComputed() || !i.getFlowType().isJump()) continue;
        LinkedHashSet<Address> t = new LinkedHashSet<>();
        for (Reference r : i.getReferencesFrom()) if (r.getReferenceType().isComputed() && r.getReferenceType().isJump() && !r.getToAddress().isExternalAddress()) t.add(r.getToAddress());
        if (t.isEmpty()) { noref++; println("no refs "+i.getAddress()+" "+i); continue; }
        try { new JumpTable(i.getAddress(), new ArrayList<>(t), true, 0).writeOverride(f); w++; } catch (Exception e) { println("err "+i.getAddress()+" "+e); }
      }
      CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
    }
    println("overrides "+w+" noRefs "+noref);
  }
}

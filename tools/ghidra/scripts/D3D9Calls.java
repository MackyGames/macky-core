// Read-only. Mapa de llamadas COM a D3D9: d3d9_calls.tsv y d3d9_queries.tsv. Args: dir de salida.
// Tipado por propagación aproximada: Direct3DCreate9 -> IDirect3D9 -> CreateDevice(out) -> Device -> Create*/Get*(out) -> objetos.
// Los punteros se siguen en registros, locales (EBP/ESP+off) y campos/globales (clave = offset o dirección). Confianza por fila:
//  alta = 'this' tipado por propagación y el offset es válido en esa interfaz; media = tipo por clave de campo compartida/único candidato;
//  baja = varios candidatos posibles (se listan todos y se atribuye al primero por prioridad).
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.lang.Register;
import ghidra.program.model.mem.*;
import java.io.*;
import java.util.*;

public class D3D9Calls extends GhidraScript {
  static final String[] IUNK = {"QueryInterface","AddRef","Release"};
  static String[] cat(String[] a, String... b){ String[] r = Arrays.copyOf(a, a.length+b.length); System.arraycopy(b,0,r,a.length,b.length); return r; }
  static final String[] RES = cat(IUNK,"GetDevice","SetPrivateData","GetPrivateData","FreePrivateData","SetPriority","GetPriority","PreLoad","GetType");
  static final String[] BTEX = cat(RES,"SetLOD","GetLOD","GetLevelCount","SetAutoGenFilterType","GetAutoGenFilterType","GenerateMipSubLevels");
  Map<String,String[]> M = new LinkedHashMap<>();
  void defs() {
    M.put("IDirect3D9", cat(IUNK,"RegisterSoftwareDevice","GetAdapterCount","GetAdapterIdentifier","GetAdapterModeCount","EnumAdapterModes","GetAdapterDisplayMode","CheckDeviceType","CheckDeviceFormat","CheckDeviceMultiSampleType","CheckDepthStencilMatch","CheckDeviceFormatConversion","GetDeviceCaps","GetAdapterMonitor","CreateDevice"));
    M.put("IDirect3DDevice9", cat(IUNK,"TestCooperativeLevel","GetAvailableTextureMem","EvictManagedResources","GetDirect3D","GetDeviceCaps","GetDisplayMode","GetCreationParameters","SetCursorProperties","SetCursorPosition","ShowCursor","CreateAdditionalSwapChain","GetSwapChain","GetNumberOfSwapChains","Reset","Present","GetBackBuffer","GetRasterStatus","SetDialogBoxMode","SetGammaRamp","GetGammaRamp","CreateTexture","CreateVolumeTexture","CreateCubeTexture","CreateVertexBuffer","CreateIndexBuffer","CreateRenderTarget","CreateDepthStencilSurface","UpdateSurface","UpdateTexture","GetRenderTargetData","GetFrontBufferData","StretchRect","ColorFill","CreateOffscreenPlainSurface","SetRenderTarget","GetRenderTarget","SetDepthStencilSurface","GetDepthStencilSurface","BeginScene","EndScene","Clear","SetTransform","GetTransform","MultiplyTransform","SetViewport","GetViewport","SetMaterial","GetMaterial","SetLight","GetLight","LightEnable","GetLightEnable","SetClipPlane","GetClipPlane","SetRenderState","GetRenderState","CreateStateBlock","BeginStateBlock","EndStateBlock","SetClipStatus","GetClipStatus","GetTexture","SetTexture","GetTextureStageState","SetTextureStageState","GetSamplerState","SetSamplerState","ValidateDevice","SetPaletteEntries","GetPaletteEntries","SetCurrentTexturePalette","GetCurrentTexturePalette","SetScissorRect","GetScissorRect","SetSoftwareVertexProcessing","GetSoftwareVertexProcessing","SetNPatchMode","GetNPatchMode","DrawPrimitive","DrawIndexedPrimitive","DrawPrimitiveUP","DrawIndexedPrimitiveUP","ProcessVertices","CreateVertexDeclaration","SetVertexDeclaration","GetVertexDeclaration","SetFVF","GetFVF","CreateVertexShader","SetVertexShader","GetVertexShader","SetVertexShaderConstantF","GetVertexShaderConstantF","SetVertexShaderConstantI","GetVertexShaderConstantI","SetVertexShaderConstantB","GetVertexShaderConstantB","SetStreamSource","GetStreamSource","SetStreamSourceFreq","GetStreamSourceFreq","SetIndices","GetIndices","CreatePixelShader","SetPixelShader","GetPixelShader","SetPixelShaderConstantF","GetPixelShaderConstantF","SetPixelShaderConstantI","GetPixelShaderConstantI","SetPixelShaderConstantB","GetPixelShaderConstantB","DrawRectPatch","DrawTriPatch","DeletePatch","CreateQuery"));
    M.put("IDirect3DTexture9", cat(BTEX,"GetLevelDesc","GetSurfaceLevel","LockRect","UnlockRect","AddDirtyRect"));
    M.put("IDirect3DCubeTexture9", cat(BTEX,"GetLevelDesc","GetCubeMapSurface","LockRect","UnlockRect","AddDirtyRect"));
    M.put("IDirect3DVolumeTexture9", cat(BTEX,"GetLevelDesc","GetVolumeLevel","LockBox","UnlockBox","AddDirtyBox"));
    M.put("IDirect3DSurface9", cat(RES,"GetContainer","GetDesc","LockRect","UnlockRect","GetDC","ReleaseDC"));
    M.put("IDirect3DVertexBuffer9", cat(RES,"Lock","Unlock","GetDesc"));
    M.put("IDirect3DIndexBuffer9", cat(RES,"Lock","Unlock","GetDesc"));
    M.put("IDirect3DVertexDeclaration9", cat(IUNK,"GetDevice","GetDeclaration"));
    M.put("IDirect3DVertexShader9", cat(IUNK,"GetDevice","GetFunction"));
    M.put("IDirect3DPixelShader9", cat(IUNK,"GetDevice","GetFunction"));
    M.put("IDirect3DQuery9", cat(IUNK,"GetDevice","GetType","GetDataSize","Issue","GetData"));
    M.put("IDirect3DStateBlock9", cat(IUNK,"GetDevice","Capture","Apply"));
    M.put("IDirect3DSwapChain9", cat(IUNK,"Present","GetFrontBufferData","GetBackBuffer","GetRasterStatus","GetDisplayMode","GetDevice","GetPresentParameters"));
  }
  // método de creación/obtención en Device (índice vtable) -> tipo devuelto por su último parámetro (out) ; para CreateX el out es el penúltimo (el último es pSharedHandle)
  Map<String,int[]> AR = new HashMap<>();
  static int[] ia(String t){ String[] p=t.trim().split("\\s+"); int[] r=new int[p.length]; for(int i=0;i<p.length;i++) r[i]=Integer.parseInt(p[i]); return r; }
  static int[] icat(int[] a,int[] b){ int[] r=Arrays.copyOf(a,a.length+b.length); System.arraycopy(b,0,r,a.length,b.length); return r; }
  void arities(){
    int[] U=ia("2 0 0"), R=icat(U,ia("1 5 3 1 1 0 0 0")), B=icat(R,ia("1 0 0 1 0 0"));
    AR.put("IDirect3D9", icat(U,ia("1 0 3 2 4 2 5 6 6 5 3 3 1 6")));
    AR.put("IDirect3DDevice9", icat(U,ia("0 0 0 1 1 2 1 3 3 1 2 2 0 1 4 4 2 1 3 2 8 9 7 5 5 7 7 4 2 2 2 5 3 6 2 2 1 1 0 0 6 2 2 2 1 1 1 1 2 2 2 2 2 2 2 2 2 0 1 1 1 2 2 3 3 3 3 1 2 2 1 1 1 1 1 0 1 0 3 6 5 8 6 2 1 1 1 1 2 1 1 3 3 3 3 3 3 4 4 2 2 1 1 2 1 1 3 3 3 3 3 3 3 3 1 2")));
    AR.put("IDirect3DTexture9", icat(B,ia("2 2 4 1 1")));
    AR.put("IDirect3DCubeTexture9", icat(B,ia("2 3 5 2 2")));
    AR.put("IDirect3DVolumeTexture9", icat(B,ia("2 2 4 1 1")));
    AR.put("IDirect3DSurface9", icat(R,ia("2 1 3 0 1 1")));
    AR.put("IDirect3DVertexBuffer9", icat(R,ia("4 0 1")));
    AR.put("IDirect3DIndexBuffer9", icat(R,ia("4 0 1")));
    AR.put("IDirect3DVertexDeclaration9", icat(U,ia("1 2")));
    AR.put("IDirect3DVertexShader9", icat(U,ia("1 2")));
    AR.put("IDirect3DPixelShader9", icat(U,ia("1 2")));
    AR.put("IDirect3DQuery9", icat(U,ia("1 0 0 1 3")));
    AR.put("IDirect3DStateBlock9", icat(U,ia("1 0 0")));
    AR.put("IDirect3DSwapChain9", icat(U,ia("5 1 3 1 1 1 1")));
    for (Map.Entry<String,String[]> e : M.entrySet()) if (AR.get(e.getKey()).length != e.getValue().length) println("ARIDAD DESALINEADA " + e.getKey() + " " + AR.get(e.getKey()).length + " vs " + e.getValue().length);
  }
  Map<String,String> OUT = new HashMap<>(); Map<String,Integer> OUTPOS = new HashMap<>(); // posición del out-param contando desde 0 como primer argumento (sin this)
  void outs() {
    String D="IDirect3DDevice9";
    o(D,"CreateAdditionalSwapChain","IDirect3DSwapChain9",1); o(D,"GetSwapChain","IDirect3DSwapChain9",1); o(D,"GetBackBuffer","IDirect3DSurface9",3);
    o(D,"CreateTexture","IDirect3DTexture9",6); o(D,"CreateVolumeTexture","IDirect3DVolumeTexture9",7); o(D,"CreateCubeTexture","IDirect3DCubeTexture9",5);
    o(D,"CreateVertexBuffer","IDirect3DVertexBuffer9",4); o(D,"CreateIndexBuffer","IDirect3DIndexBuffer9",4);
    o(D,"CreateRenderTarget","IDirect3DSurface9",6); o(D,"CreateDepthStencilSurface","IDirect3DSurface9",6); o(D,"CreateOffscreenPlainSurface","IDirect3DSurface9",4);
    o(D,"GetRenderTarget","IDirect3DSurface9",1); o(D,"GetDepthStencilSurface","IDirect3DSurface9",0);
    o(D,"CreateStateBlock","IDirect3DStateBlock9",1); o(D,"EndStateBlock","IDirect3DStateBlock9",0);
    o(D,"CreateVertexDeclaration","IDirect3DVertexDeclaration9",1); o(D,"GetVertexDeclaration","IDirect3DVertexDeclaration9",0);
    o(D,"CreateVertexShader","IDirect3DVertexShader9",1); o(D,"CreatePixelShader","IDirect3DPixelShader9",1); o(D,"CreateQuery","IDirect3DQuery9",1);
    o(D,"GetDirect3D","IDirect3D9",0);
    o("IDirect3D9","CreateDevice","IDirect3DDevice9",5);
    o("IDirect3DTexture9","GetSurfaceLevel","IDirect3DSurface9",1); o("IDirect3DCubeTexture9","GetCubeMapSurface","IDirect3DSurface9",2);
  }
  void o(String i,String m,String t,int pos){ OUT.put(i+"."+m,t); OUTPOS.put(i+"."+m,pos); }

  static class Site { String iface; int off; String method; String conf; Address at; Address fn; String cands; }
  Map<String,List<String>> rows = new TreeMap<>();
  Map<String,Integer> cnt = new HashMap<>(); Map<String,List<Address>> ex = new HashMap<>(); Map<String,String> confOf = new HashMap<>();
  Map<String,String> retType = new HashMap<>(); Map<String,String> fieldType = new HashMap<>();   // clave de campo/global -> interfaz
  Map<String,Integer> fieldVotes = new HashMap<>();
  PrintWriter qw;
  List<Object[]> sites = new ArrayList<>(); // {Function, Instruction, ifaceOrNull, off, regSourceKey}
  Listing L; FunctionManager FM; SymbolTable ST; ReferenceManager RM;

  public void run() throws Exception {
    defs(); outs(); arities();
    String dir = getScriptArgs()[0];
    L = currentProgram.getListing(); FM = currentProgram.getFunctionManager(); ST = currentProgram.getSymbolTable(); RM = currentProgram.getReferenceManager();
    qw = new PrintWriter(new FileWriter(dir + "/d3d9_queries.tsv"));
    qw.println("method\tsite\tfunction\timmediates\tconfidence");
    // direcciones de IAT de Direct3DCreate9
    Set<Address> create9 = new HashSet<>();
    for (Symbol s : ST.getSymbols("Direct3DCreate9")) { create9.add(s.getAddress()); }
    println("Direct3DCreate9 symbols: " + create9);
    // 2 pasadas: la primera aprende tipos de campo; la segunda los usa
    for (int pass = 0; pass < 6; pass++) { rows.clear(); cnt.clear(); ex.clear(); confOf.clear(); processAll(create9, pass == 5, dir); println("pass " + pass + " fields typed " + fieldType.size()); }
    try (PrintWriter w = new PrintWriter(new FileWriter(dir + "/d3d9_calls.tsv"))) {
      w.println("interface\tvtable_offset\tmethod\tcall_sites\texample_sites\tconfidence");
      List<String> keys = new ArrayList<>(cnt.keySet()); Collections.sort(keys);
      for (String k : keys) {
        String[] p = k.split("\\|"); StringBuilder e = new StringBuilder();
        List<Address> l = ex.get(k); for (int i = 0; i < Math.min(5, l.size()); i++) { if (i>0) e.append(','); e.append(l.get(i)); }
        w.println(p[0] + "\t0x" + Integer.toHexString(Integer.parseInt(p[1])) + "\t" + p[2] + "\t" + cnt.get(k) + "\t" + e + "\t" + confOf.get(k));
      }
    }
    qw.close();
    println("listo");
  }

  // clave textual para un operando de memoria
  String memKey(Instruction i, int op, Map<String,String> regs) {
    // [reg+disp] / [abs]
    Object[] o = i.getOpObjects(op);
    String s = i.getDefaultOperandRepresentation(op);
    Reference[] rf = i.getOperandReferences(op);
    for (Reference r : rf) if (r.isMemoryReference() && r.getToAddress().isMemoryAddress() && o.length <= 1) return "G" + r.getToAddress();
    Register base = null; long disp = 0; int nreg = 0;
    for (Object x : o) { if (x instanceof Register) { if (base == null) base = (Register) x; nreg++; } else if (x instanceof Scalar) disp = ((Scalar) x).getSignedValue(); }
    if (base == null || nreg != 1) return null;
    String bn = base.getName();
    if (bn.equals("EBP") || bn.equals("ESP")) return "L" + bn + (bn.equals("ESP") ? "?" : "") + disp;
    return "F" + Long.toHexString(disp & 0xffffffffL);  // campo genérico por offset
  }

  void processAll(Set<Address> create9, boolean emit, String dir) throws Exception {
    for (Function f : FM.getFunctions(true)) processFn(f, create9, emit);
  }

  void processFn(Function fn, Set<Address> create9, boolean emit) throws Exception {
    Map<String,String> reg = new HashMap<>();      // registro (32 bits) -> interfaz
    Map<String,String> regSrc = new HashMap<>();   // registro -> clave de memoria de la que se cargó
    Map<String,String> vtab = new HashMap<>();     // registro cargado con vtable -> interfaz del objeto
    Map<String,String> loc = new HashMap<>();
    Map<String,Long> kst = new HashMap<>();
    // pendiente: out-param (clave local/campo) -> interfaz esperada, tras el call
    List<String[]> pushes = new ArrayList<>();     // pilas de pushes recientes: {clave|""|imm}
    String pending = null;
    InstructionIterator it = L.getInstructions(fn.getBody(), true);
    String lastCallIface = null; String lastCreateKey = null; String lastCreateType = null; Instruction prev = null;
    Deque<Object[]> pushed = new ArrayDeque<>(); // {kind, value, regLeaImm}
    while (it.hasNext()) {
      Instruction i = it.next(); String m = i.getMnemonicString();
      if (m.equals("PUSH")) {
        Object[] o = i.getOpObjects(0);
        String kind = "?"; Object val = null;
        if (i.getOperandType(0) == ghidra.program.model.lang.OperandType.SCALAR || (o.length==1 && o[0] instanceof Scalar)) { kind = "imm"; val = ((Scalar) o[0]).getValue(); }
        else if (o.length == 1 && o[0] instanceof Register) { String rn = ((Register) o[0]).getName(); if (kst.containsKey(rn)) { kind = "imm"; val = kst.get(rn); } else { kind = "reg"; val = rn; } }
        else { kind = "mem"; val = memKey(i, 0, reg); }
        pushed.push(new Object[]{kind, val, i.getAddress()});
        if (pushed.size() > 16) { ((ArrayDeque<Object[]>) pushed).removeLast(); }
        continue;
      }
      if (m.equals("LEA") && i.getOpObjects(0).length == 1) {
        String dst = i.getRegister(0) != null ? i.getRegister(0).getName() : null;
        String k = memKey(i, 1, reg);
        if (dst != null) { if (k != null) regSrc.put(dst, "&" + k); else regSrc.remove(dst); reg.remove(dst); vtab.remove(dst); }
        continue;
      }
      if (m.equals("MOV") && i.getNumOperands() == 2 && i.getRegister(0) != null) {
        Object[] o1 = i.getOpObjects(1);
        if (i.getRegister(1) == null && o1.length == 1 && o1[0] instanceof Scalar && i.getOperandReferences(1).length == 0) kst.put(i.getRegister(0).getName(), ((Scalar) o1[0]).getValue());
        else if (i.getRegister(1) != null && kst.containsKey(i.getRegister(1).getName())) kst.put(i.getRegister(0).getName(), kst.get(i.getRegister(1).getName()));
        else kst.remove(i.getRegister(0).getName());
      }
      if (m.equals("XOR") && i.getRegister(0) != null && i.getRegister(1) != null && i.getRegister(0).getName().equals(i.getRegister(1).getName())) kst.put(i.getRegister(0).getName(), 0L);
      else if (!m.equals("MOV") && !m.equals("PUSH") && !m.equals("CALL") && i.getRegister(0) != null && !m.equals("CMP") && !m.equals("TEST")) kst.remove(i.getRegister(0).getName());
      if (m.equals("MOV") && i.getNumOperands() == 2) {
        Register d = i.getRegister(0);
        if (d != null && d.getBitLength() == 32) {
          String dn = d.getName();
          boolean srcMem = i.getOperandType(1) != 0 && i.getRegister(1) == null && i.getOpObjects(1).length > 0 && !(i.getOpObjects(1)[0] instanceof Scalar && i.getOpObjects(1).length == 1 && i.getOperandReferences(1).length == 0);
          Register s = i.getRegister(1);
          if (s != null) { String sn = s.getName(); put(reg, dn, reg.get(sn)); put(regSrc, dn, regSrc.get(sn)); put(vtab, dn, vtab.get(sn)); }
          else if ((i.getOperandType(1) & ghidra.program.model.lang.OperandType.DYNAMIC) != 0 || (i.getOperandType(1) & ghidra.program.model.lang.OperandType.ADDRESS) != 0) {
            String k = memKey(i, 1, reg);
            vtab.remove(dn); regSrc.remove(dn); reg.remove(dn);
            if (k != null) {
              // ¿es carga de vtable ([reg])? -> disp 0 con base tipada
              Object[] ops = i.getOpObjects(1);
              if (ops.length == 1 && ops[0] instanceof Register && reg.containsKey(((Register) ops[0]).getName())) { vtab.put(dn, reg.get(((Register) ops[0]).getName())); }
              else {
                String t = k.startsWith("L") ? loc.get(k) : fieldType.get(k);
                if (t != null && !k.startsWith("L") && k.startsWith("F") && false) t = null;
                if (t != null) reg.put(dn, k.startsWith("F") ? t + "@M" : t);
                regSrc.put(dn, k);
              }
            }
          } else { reg.remove(dn); regSrc.remove(dn); vtab.remove(dn); if (i.getOperandType(1) == ghidra.program.model.lang.OperandType.SCALAR || (i.getOpObjects(1).length==1 && i.getOpObjects(1)[0] instanceof Scalar)) {} }
        } else if (d == null) {
          // store: MOV [mem], reg
          Register s = i.getRegister(1);
          if (s != null) {
            String k = memKey(i, 0, reg);
            String t = reg.get(s.getName()); if (t != null && t.endsWith("@M")) t = t.substring(0, t.length()-2);
            if (k != null && t != null) { if (k.startsWith("L")) loc.put(k, t); else learn(k, t); }
          }
        }
        continue;
      }
      if (m.equals("XOR") || m.equals("ADD") || m.equals("SUB") || m.equals("POP") || m.equals("OR") || m.equals("AND") || m.equals("MOVZX") || m.equals("MOVSX") || m.equals("IMUL") || m.equals("SHL") || m.equals("SHR") || m.equals("INC") || m.equals("DEC") || m.equals("NEG") || m.equals("NOT")) {
        Register d = i.getRegister(0); if (d != null && !m.equals("ADD") || (d != null && m.equals("ADD") && (i.getRegister(0).getName().equals("ESP")))) { reg.remove(d.getName()); regSrc.remove(d.getName()); vtab.remove(d.getName()); }
        else if (d != null) { reg.remove(d.getName()); regSrc.remove(d.getName()); vtab.remove(d.getName()); }
        if (m.equals("ADD") && i.getRegister(0) != null && i.getRegister(0).getName().equals("ESP")) pushed.clear();
        continue;
      }
      if (m.equals("CALL")) {
        Object[] ops = i.getOpObjects(0);
        // import Direct3DCreate9
        boolean isCreate9 = false;
        for (Reference r : i.getReferencesFrom()) { if (create9.contains(r.getToAddress())) isCreate9 = true; Address tt = r.getToAddress(); Symbol ps = ST.getPrimarySymbol(tt); if (ps != null && ps.getName().equals("Direct3DCreate9")) isCreate9 = true; if (!isCreate9) { Reference[] rr = RM.getReferencesFrom(tt); for (Reference q : rr) { Symbol es = ST.getPrimarySymbol(q.getToAddress()); if (es != null && es.getName().equals("Direct3DCreate9")) isCreate9 = true; } } }
        if (!isCreate9) { Function g = i.getFlows().length>0 ? FM.getFunctionAt(i.getFlows()[0]) : null; if (g != null && g.isThunk() && g.getName().equals("Direct3DCreate9")) isCreate9 = true; }
        if (isCreate9) { reg.clear(); reg.put("EAX", "IDirect3D9"); regSrc.remove("EAX"); pushed.clear(); lastCreateKey = null; continue; }
        // llamada indirecta [reg + off]
        if (i.getFlowType().isComputed() || (ops.length >= 1 && i.getOperandType(0) != 0 && i.getRegister(0) == null && !(ops.length==1 && ops[0] instanceof ghidra.program.model.address.Address))) {
          Register base = null; long disp = 0; int nreg = 0;
          for (Object x : ops) { if (x instanceof Register) { if (base == null) base = (Register) x; nreg++; } else if (x instanceof Scalar) disp = ((Scalar) x).getSignedValue(); }
          if (nreg == 1 && base != null && disp >= 0 && disp < 0x800 && (disp & 3) == 0 && !base.getName().equals("EBP") && !base.getName().equals("ESP")) {
            int off = (int) disp; String iface = null; String conf = "alta";
            String tv = vtab.get(base.getName());
            if (tv != null) {
              boolean med = tv.endsWith("@M"); if (med) tv = tv.substring(0, tv.length()-2);
              String[] cs = tv.split("\\|"); int np = pushed.size();
              List<String> okc = new ArrayList<>();
              for (String c : cs) { if (off/4 < M.get(c).length) { if ((off/4 >= 3 && (med || cs.length > 1)) ? (AR.get(c)[off/4] + 1 == np) : true) okc.add(c); } }
              boolean relaxed = false; if (okc.isEmpty() && cs.length == 1 && off/4 >= 3 && off/4 < M.get(cs[0]).length) { okc.add(cs[0]); relaxed = true; }
              if (okc.isEmpty()) { pushed.clear(); reg.remove("EAX"); regSrc.remove("EAX"); vtab.remove("EAX"); continue; }
              iface = okc.get(0);
              if (off/4 < 3) { if (med || cs.length > 1) { /* IUnknown sin evidencia de aridad: ambiguo, sólo si tipo exacto */ if (med || cs.length > 1) { pushed.clear(); reg.remove("EAX"); regSrc.remove("EAX"); vtab.remove("EAX"); continue; } } }
              else if (relaxed) conf = "baja (tipo por campo, aridad no coincide: pushes=" + np + ")";
              else if (med || cs.length > 1) conf = "media (campo por offset" + (cs.length>1 ? ", " + okc.size() + " de " + cs.length + " tipos compatibles" : "") + ", aridad coincide)";
              else conf = "alta";
            }
            if (iface == null) { pushed.clear(); reg.remove("EAX"); regSrc.remove("EAX"); vtab.remove("EAX"); continue; }
            String method = M.get(iface)[off / 4];
            String key = iface + "|" + off + "|" + method;
            cnt.merge(key, 1, Integer::sum); ex.computeIfAbsent(key, z -> new ArrayList<>()).add(i.getAddress());
            String prevConf = confOf.get(key); confOf.put(key, worse(prevConf, conf));
            // consultas de capacidades
            if (emit && ((iface.equals("IDirect3D9") && (method.startsWith("CheckDevice") || method.equals("CheckDepthStencilMatch") || method.equals("GetDeviceCaps"))) || (iface.equals("IDirect3DDevice9") && method.equals("GetDeviceCaps")))) qlog(fn, i, iface.equals("IDirect3D9") ? method : "Device::GetDeviceCaps", pushed, conf);
            // out-param -> tipado
            String okey = iface + "." + method;
            reg.remove("EAX"); regSrc.remove("EAX"); vtab.remove("EAX");
            if (OUT.containsKey(okey)) {
              int pos = OUTPOS.get(okey);
              // pushes más recientes: [this] está en el tope (último push), args en orden inverso: argN... arg0 luego this
              Object[][] st = pushed.toArray(new Object[0][]);
              // st[0] = último push (this). arg k está en st[1+k]
              if (1 + pos < st.length) {
                Object[] p = st[1 + pos];
                String k = null;
                if ("reg".equals(p[0])) { String rs = regSrc.get((String) p[1]); if (rs != null && rs.startsWith("&")) k = rs.substring(1); }
                else if ("imm".equals(p[0])) { k = "G" + toAddr(((Long) p[1])); }
                if (k != null) { String t = OUT.get(okey); if (k.startsWith("L")) loc.put(k, t); else learn(k, t); }
              }
              // regSrc de LEA sólo válido en el mismo bloque; EAX = HRESULT, no se tipa
            }
            pushed.clear();
            continue;
          }
        }
        // llamada normal: se pierde el estado volátil
        for (String r : new String[]{"EAX","ECX","EDX"}) { reg.remove(r); regSrc.remove(r); vtab.remove(r); kst.remove(r); }
        { Address[] fl = i.getFlows(); if (fl.length > 0) { String rt = retType.get(fl[0].toString()); if (rt != null) reg.put("EAX", rt); } }
        // en cdecl/thiscall el out-param podría ser devuelto en EAX por una función propia; no se sigue.
        pushed.clear();
        continue;
      }
      if (m.startsWith("RET")) { String te = reg.get("EAX"); if (te != null) { String old = retType.get(fn.getEntryPoint().toString()); if (old == null) retType.put(fn.getEntryPoint().toString(), te.endsWith("@M") ? te : te + "@M"); } continue; }
      if (m.startsWith("J")) { /* no se reinicia el estado: aproximación lineal */ continue; }
    }
  }
  void put(Map<String,String> m, String k, String v) { if (v == null) m.remove(k); else m.put(k, v); }
  void learn(String k, String t) { for (String x : t.split("\\|")) { String old = fieldType.get(k); if (old == null) fieldType.put(k, x); else if (!Arrays.asList(old.split("\\|")).contains(x)) fieldType.put(k, old + "|" + x); } }
  String worse(String a, String b) { if (a == null) return b; if (a.startsWith("baja") || b.startsWith("baja")) return a.startsWith("baja") ? a : b; if (a.startsWith("media") || b.startsWith("media")) return a.startsWith("media") ? a : b; return a; }

  void qlog(Function fn, Instruction call, String method, Deque<Object[]> pushed, String conf) {
    // args inmediatos del tope: st[0]=this, st[1..]= arg0,...
    Object[][] st = pushed.toArray(new Object[0][]);
    StringBuilder sb = new StringBuilder();
    for (int k = 1; k < st.length && k <= 8; k++) {
      Object[] p = st[k]; sb.append("arg").append(k-1).append('=');
      if ("imm".equals(p[0])) sb.append("0x").append(Long.toHexString((Long) p[1])); else sb.append("?");
      sb.append(' ');
    }
    qw.println(method + "\t" + call.getAddress() + "\t" + fn.getEntryPoint() + "\t" + sb.toString().trim() + "\t" + conf);
  }
}

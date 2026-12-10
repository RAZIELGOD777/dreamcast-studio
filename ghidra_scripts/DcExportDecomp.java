// Dreamcast Studio: export every function's decompiled C after analysis.
// Writes <out>/functions.json (name, address, size, file) and <out>/c/<address>.c, plus
// <out>/progress.txt with "done/total" while it runs. For building, it also writes
// <out>/globals.json (every global the decompiler used, with the type it gave it) and
// <out>/types.h (the program's own data types).
// @category DreamcastStudio
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileOptions;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.data.DataType;
import ghidra.program.model.data.DataTypeWriter;
import ghidra.program.model.pcode.HighSymbol;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;

import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;

public class DcExportDecomp extends GhidraScript {

    private static String json(String s) {
        StringBuilder b = new StringBuilder("\"");
        for (char ch : s.toCharArray()) {
            if (ch == '"' || ch == '\\') b.append('\\').append(ch);
            else if (ch < 0x20) b.append(String.format("\\u%04x", (int) ch));
            else b.append(ch);
        }
        return b.append('"').toString();
    }

    private static void write(File f, String text) throws Exception {
        try (Writer w = new OutputStreamWriter(new FileOutputStream(f), StandardCharsets.UTF_8)) {
            w.write(text);
        }
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File(args.length > 0 ? args[0] : "decomp");
        File cdir = new File(out, "c");
        cdir.mkdirs();

        List<Function> funcs = new ArrayList<>();
        FunctionIterator it = currentProgram.getFunctionManager().getFunctions(true);
        while (it.hasNext()) funcs.add(it.next());

        DecompInterface dec = new DecompInterface();
        dec.setOptions(new DecompileOptions());
        dec.openProgram(currentProgram);

        StringBuilder index = new StringBuilder("[\n");
        Map<String, String> globals = new TreeMap<>();
        int done = 0, failed = 0;
        for (Function f : funcs) {
            if (monitor.isCancelled()) break;
            String addr = f.getEntryPoint().toString();
            String code;
            String sig = "";
            DecompileResults r = dec.decompileFunction(f, 60, monitor);
            if (r != null && r.decompileCompleted() && r.getDecompiledFunction() != null) {
                code = r.getDecompiledFunction().getC();
                sig = r.getDecompiledFunction().getSignature();
                if (r.getHighFunction() != null) {
                    Iterator<HighSymbol> gs = r.getHighFunction().getGlobalSymbolMap().getSymbols();
                    while (gs.hasNext()) {
                        HighSymbol g = gs.next();
                        DataType dt = g.getDataType();
                        if (g.getName() == null || dt == null || globals.containsKey(g.getName())) continue;
                        String ga = g.getStorage() != null && g.getStorage().getMinAddress() != null
                                ? g.getStorage().getMinAddress().toString() : "";
                        globals.put(g.getName(), "{\"name\":" + json(g.getName()) + ",\"addr\":" + json(ga)
                                + ",\"type\":" + json(dt.getDisplayName()) + ",\"size\":" + dt.getLength() + "}");
                    }
                }
            } else {
                failed++;
                code = "/* " + f.getName() + " @ " + addr + ": the decompiler could not finish this function"
                        + (r != null && r.getErrorMessage() != null ? ": " + r.getErrorMessage().trim() : "") + " */\n";
            }
            write(new File(cdir, addr + ".c"), code);
            if (done > 0) index.append(",\n");
            index.append("{\"name\":").append(json(f.getName()))
                 .append(",\"addr\":").append(json(addr))
                 .append(",\"size\":").append(f.getBody().getNumAddresses())
                 .append(",\"sig\":").append(json(sig == null ? "" : sig))
                 .append(",\"file\":").append(json("c/" + addr + ".c")).append('}');
            done++;
            if (done % 50 == 0) write(new File(out, "progress.txt"), done + "/" + funcs.size());
        }
        dec.dispose();
        index.append("\n]\n");
        write(new File(out, "functions.json"), index.toString());
        write(new File(out, "globals.json"), "[\n" + String.join(",\n", globals.values()) + "\n]\n");
        try (Writer w = new OutputStreamWriter(new FileOutputStream(new File(out, "types.h")), StandardCharsets.UTF_8)) {
            new DataTypeWriter(currentProgram.getDataTypeManager(), w).write(monitor);
        } catch (Exception e) {
            write(new File(out, "types.h"), "/* the data types could not be written: " + e + " */\n");
        }
        write(new File(out, "progress.txt"), done + "/" + funcs.size() + " done, " + failed + " failed");
        println("DcExportDecomp: " + done + " functions exported, " + failed + " failed, to " + out);
    }
}

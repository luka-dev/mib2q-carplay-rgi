import java.io.*;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.jar.*;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Narrow inserts into pinned stock TerminalMode classes. No regenerated FSM/source or
 * consent bypass: ordinary stock Yes/No, checkbox and persistence run on, while wired USB
 * iPhones either hand over to full Wired CarPlay (USB CarPlay = On) or stay charge-only
 * with zero iPod takeover (USB CarPlay = Off). */
public final class TransportDevicePatch {
    static final String ROOT = "de/audi/app/terminalmode/";
    static final String POLICY = "com/luka/carplay/core/TransportDevicePolicy";
    static final String CONTEXT = "L" + ROOT + "IContext;";
    static final String DEVICE = "L" + ROOT + "device/TMDevice;";
    static final String CONTROL = "L" + ROOT + "device/TMDeviceControl;";
    static final String LIST = "Lde/audi/atip/utils/generics/GList;";
    static final String MAP = "Lde/audi/atip/utils/generics/GMap;";
    static final String DSI = "Lorg/dsi/ifc/smartphoneintegration/Device;";
    static final String PHYSICAL = ROOT + "device/PhysicalDevice";
    static final String CONN_STATE = "L" + PHYSICAL + "$ConnectState;";
    static final String NEW_DEVICE = ROOT + "hmi/NewDeviceHMIHandler";
    static final String AUTO_ACTIVATOR = ROOT + "AutomaticDeviceActivator$EventListener";

    static byte[] read(JarFile jar, String name) throws IOException {
        try (InputStream in = jar.getInputStream(jar.getJarEntry(name + ".class"));
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] chunk = new byte[8192]; int n;
            while ((n = in.read(chunk)) != -1) out.write(chunk, 0, n);
            return out.toByteArray();
        }
    }
    static String sha(byte[] bytes) throws Exception {
        StringBuilder s = new StringBuilder();
        for (byte b : MessageDigest.getInstance("SHA-256").digest(bytes)) s.append(String.format("%02x", b & 255));
        return s.toString();
    }
    static void require(boolean condition, String message) {
        if (!condition) throw new IllegalArgumentException(message);
    }
    static InsnList prepare(String owner, String method, String arg) {
        InsnList code = new InsnList();
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, owner, "context", CONTEXT));
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, method,
                                   "(" + CONTEXT + arg + ")V", false));
        return code;
    }
    static InsnList guardIgnorePolicy(String method) {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, method,
                                   "(" + DEVICE + ")Z", false));
        code.add(new JumpInsnNode(Opcodes.IFEQ, cont));
        code.add(new InsnNode(Opcodes.RETURN));
        code.add(cont);
        return code;
    }
    static InsnList guardAllowDisconnect() {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, PHYSICAL, "device", DSI));
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, PHYSICAL, "deviceControlMap", MAP));
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKEINTERFACE, "de/audi/atip/utils/generics/GMap",
                                   "get", "(Ljava/lang/Object;)Ljava/lang/Object;", true));
        code.add(new FieldInsnNode(Opcodes.GETSTATIC, PHYSICAL, "CONNECTED", CONN_STATE));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "allowDisconnectDevice",
                                   "(" + DSI + "Ljava/lang/Object;Ljava/lang/Object;)Z", false));
        code.add(new JumpInsnNode(Opcodes.IFNE, cont));
        code.add(new InsnNode(Opcodes.ICONST_0));
        code.add(new InsnNode(Opcodes.IRETURN));
        code.add(cont);
        return code;
    }
    static byte[] canonical(ClassNode c) {
        ClassWriter writer = new ClassWriter(0); c.accept(writer); return writer.toByteArray();
    }
    static void removeBackward(InsnList list, AbstractInsnNode end, int count) {
        AbstractInsnNode cursor = end;
        for (int i = 0; i < count; i++) {
            AbstractInsnNode previous = cursor.getPrevious();
            list.remove(cursor); cursor = previous;
        }
    }
    static void removeForward(InsnList list, AbstractInsnNode start, int count) {
        AbstractInsnNode cursor = start;
        for (int i = 0; i < count; i++) {
            AbstractInsnNode next = cursor.getNext();
            list.remove(cursor); cursor = next;
        }
    }
    static void verifyPreserved(byte[] input, byte[] output, int expected) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0); new ClassReader(output).accept(changed, 0);
        int removed = 0;
        for (MethodNode m : changed.methods) {
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode) || !((MethodInsnNode)n).owner.equals(POLICY)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.name.equals("presentation")) {
                    removeBackward(m.instructions, n, 1);
                } else if (call.name.equals("prepareDisclaimer") || call.name.equals("preparePopup")) {
                    removeBackward(m.instructions, n, 4);
                } else if (call.name.equals("shouldIgnoreAutoActivation")
                        || call.name.equals("shouldIgnoreNewDevicePopup")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 2); // ALOAD 1 + INVOKESTATIC
                    removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                } else if (call.name.equals("allowDisconnectDevice")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 8); // 7 args + INVOKESTATIC
                    removeForward(m.instructions, after, 4); // IFNE + ICONST_0 + IRETURN + LabelNode
                } else if (call.name.equals("handleAlreadyActive")) {
                    // Restore exact original invokevirtual TMDeviceControl.deactivateDevice()V
                    m.instructions.insertBefore(n.getPrevious(), new MethodInsnNode(
                        Opcodes.INVOKEVIRTUAL, ROOT + "device/TMDeviceControl", "deactivateDevice", "()V", false));
                    removeBackward(m.instructions, n, 2); // ALOAD 1 + INVOKESTATIC
                } else {
                    throw new AssertionError("Unknown policy hook: " + call.name);
                }
                removed++;
            }
            for (MethodNode old : original.methods) if (old.name.equals(m.name) && old.desc.equals(m.desc)) {
                m.maxStack = old.maxStack; // The only recomputed method metadata.
            }
        }
        changed.version = original.version;
        require(removed == expected && Arrays.equals(canonical(original), canonical(changed)),
                "Stock bytecode changed outside the reviewed inserts");
    }
    static boolean hashKnown(String name, String hash) {
        if (name.equals(PHYSICAL)) {
            return hash.equals("06fe11f9ecc012a1e3db1628cd6745c045434020760bc01c0f0fda3a9904b846") // US/EU
                || hash.equals("7cf7cc1d551382a8ee466a48d8c55ea586ef69bb3ed8460587b15822063b5091") // CN MU1003
                || hash.equals("a8fc182922c1666839156caf39192535483f5a6a20bf005e6eaa9e3a84365892"); // CN MU1404
        }
        if (name.equals(NEW_DEVICE)) {
            return hash.equals("b951153589dff05e9ba3711d383a9772a5b4f3a1a3df763105365984078801cf") // US/EU/CN MU1003
                || hash.equals("80efff7860950773615cdc74cae24dcaa04951cb8c1fe4ff0f7d43be5dc7daca"); // CN MU1404
        }
        if (name.equals(AUTO_ACTIVATOR)) {
            return hash.equals("81a269193eb3ecdffee37a0884615cde196bde865b48db7b68f6694d8c13d6c6") // US/EU
                || hash.equals("4ad16d0b0a67303f05b8dcd982536a2df7a72d6c7b1c1b52e7981991175715d0") // CN MU1003
                || hash.equals("46f567096e8219cd173e9c42f3530ec449c8843cf1b22dffdf157c36e290e2a7"); // CN MU1404
        }
        return false;
    }
    static byte[] patch(String name, byte[] input) throws Exception {
        String hash = sha(input);
        require(hashKnown(name, hash),
            "Unrecognized transport UI class: " + name + " sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        require(c.name.equals(name), "Wrong class name");
        // The JXE analysis exporter marks reconstructed stock classes 49.
        // Shipping replacements, including these stock bodies, target J9/1.4.
        c.version = Opcodes.V1_4;
        int edits = 0;
        int expectedEdits;
        if (name.equals(PHYSICAL)) {
            expectedEdits = 2;
            for (MethodNode m : c.methods) {
                if (m.name.equals("<init>")) {
                    for (AbstractInsnNode n : m.instructions.toArray()) {
                        if (!(n instanceof FieldInsnNode)) continue;
                        FieldInsnNode f = (FieldInsnNode)n;
                        if (f.getOpcode() == Opcodes.PUTFIELD && f.owner.equals(name)
                            && f.name.equals("device") && f.desc.equals(DSI)) {
                            m.instructions.insertBefore(n, new MethodInsnNode(Opcodes.INVOKESTATIC,
                                POLICY, "presentation", "(" + DSI + ")" + DSI, false));
                            edits++;
                        }
                    }
                } else if (m.name.equals("disconnectDevice") && m.desc.equals("(" + CONTROL + ")Z")) {
                    m.instructions.insert(guardAllowDisconnect());
                    edits++;
                }
            }
        } else if (name.equals(NEW_DEVICE)) {
            expectedEdits = 3;
            for (MethodNode m : c.methods) {
                if (m.name.equals("setDisclaimerDevice") && m.desc.equals("(" + DEVICE + ")V")) {
                    m.instructions.insert(prepare(name, "prepareDisclaimer", DEVICE));
                    edits++;
                } else if (m.name.equals("readyForActivation") && m.desc.equals("(" + DEVICE + ")V")) {
                    m.instructions.insert(guardIgnorePolicy("shouldIgnoreNewDevicePopup"));
                    edits++;
                } else if (m.name.equals("showScreen") && m.desc.equals("(" + LIST + "Ljava/lang/String;)V")) {
                    for (AbstractInsnNode n : m.instructions.toArray()) {
                        if (!(n instanceof MethodInsnNode)) continue;
                        MethodInsnNode call = (MethodInsnNode)n;
                        if (call.owner.equals(name + "$IShowScreenStrategy") && call.name.equals("showScreen")
                            && call.desc.equals("()V")) {
                            // The original strategy receiver remains below our temporary operands.
                            m.instructions.insertBefore(n, prepare(name, "preparePopup", LIST));
                            edits++;
                        }
                    }
                }
            }
        } else if (name.equals(AUTO_ACTIVATOR)) {
            expectedEdits = 2;
            for (MethodNode m : c.methods) {
                if (m.name.equals("readyForActivation") && m.desc.equals("(" + DEVICE + ")V")) {
                    m.instructions.insert(guardIgnorePolicy("shouldIgnoreAutoActivation"));
                    edits++;
                    for (AbstractInsnNode n : m.instructions.toArray()) {
                        if (!(n instanceof MethodInsnNode)) continue;
                        MethodInsnNode call = (MethodInsnNode)n;
                        if (call.getOpcode() == Opcodes.INVOKEVIRTUAL
                            && call.owner.equals(ROOT + "device/TMDeviceControl")
                            && call.name.equals("deactivateDevice") && call.desc.equals("()V")) {
                            InsnList repl = new InsnList();
                            repl.add(new VarInsnNode(Opcodes.ALOAD, 1));
                            repl.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "handleAlreadyActive",
                                                       "(" + CONTROL + DEVICE + ")V", false));
                            m.instructions.insertBefore(n, repl);
                            m.instructions.remove(n);
                            edits++;
                        }
                    }
                }
            }
        } else {
            throw new IllegalArgumentException("Unexpected class: " + name);
        }
        require(edits == expectedEdits, "Unexpected hook count for " + name + ": " + edits + " != " + expectedEdits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyPreserved(input, result, edits);
        return result;
    }
    public static void main(String[] args) throws Exception {
        require(args.length == 2, "usage: TransportDevicePatch stock.jar output-classes");
        try (JarFile jar = new JarFile(args[0])) {
            for (String name : new String[] {PHYSICAL, NEW_DEVICE, AUTO_ACTIVATOR}) {
                Path output = Paths.get(args[1], name + ".class");
                byte[] bytes = patch(name, read(jar, name));
                Files.createDirectories(output.getParent());
                Files.write(output, bytes);
                System.out.println("Transport UI hooks: " + name + " sha256=" + sha(bytes));
            }
        }
    }
}

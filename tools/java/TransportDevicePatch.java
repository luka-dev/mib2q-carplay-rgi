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
    static final String LAST_MODE_TRACKER = ROOT + "AutomaticDeviceActivator$LastModeTracker";
    static final String LAST_MODE_PREDICATE = ROOT + "AutomaticDeviceActivator$LastModeTracker$1$1";
    static final String INTER_APP = ROOT + "TMInterAppHandler";
    static final String CARPLAY_PAUSE_ACTION = ROOT + "smartphone/carplay/CarPlayDSIManager$2";
    static final String REMINDER = "de/audi/app/wirelesscharging/core/ReminderPopupHandler";
    static final String REMINDER_LISTENER = REMINDER + "$ReminderTMUpdateListener";
    static final String REMINDER_SERVICE_PROVIDER = "de/audi/app/wirelesscharging/core/WirelessChargingServiceProvider";
    static final String TM_DTO = "de/audi/atip/interapp/terminalmode/TerminalModeDevice";
    static final String TM_LISTENER_BASE = "de/audi/atip/interapp/terminalmode/DefaultTerminalModeUpdateListener";
    static final String CO_MA_SMARTPHONE = "de/audi/app/connectivity/manager/contents/CoMaDeviceSmartphone";
    static final String READY_FOR_CONNECT = ROOT + "device/TMDeviceControl$SM$BaseState$DiscoveredState$ReadyForConnect";
    static final String TM_CONTROL = ROOT + "device/TMDeviceControl";
    static final String STATE_MACHINE = "Lde/audi/atip/utils/statemachine/StateMachine;";
    static final String DEVICE_MANAGER_IFACE = "L" + ROOT + "device/TMDeviceControl$IDeviceControlToDeviceManager;";
    static final String TM_DEVICE_DTO = "Lde/audi/atip/interapp/terminalmode/TerminalModeDevice;";
    static final String PAUSE_EXECUTE_DESC = "(Lde/audi/tghu/command/CommandList;L" + ROOT
        + "statemachine/TMState;L" + ROOT + "statemachine/IRequestor;J)V";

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
    static InsnList guardIgnorePolicyBool(String method) {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, method,
                                   "(" + DEVICE + ")Z", false));
        code.add(new JumpInsnNode(Opcodes.IFEQ, cont));
        code.add(new InsnNode(Opcodes.ICONST_0));
        code.add(new InsnNode(Opcodes.IRETURN));
        code.add(cont);
        return code;
    }
    static InsnList guardManualActivation() {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        code.add(new VarInsnNode(Opcodes.ALOAD, 2));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "interceptManualActivation",
                                   "(" + CONTROL + ")Z", false));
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
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, PHYSICAL, "deviceControlMap", MAP));
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKEINTERFACE, "de/audi/atip/utils/generics/GMap",
                                   "get", "(Ljava/lang/Object;)Ljava/lang/Object;", true));
        code.add(new FieldInsnNode(Opcodes.GETSTATIC, PHYSICAL, "CONNECTED", CONN_STATE));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "allowDisconnectDevice",
                                   "(" + DSI + CONTROL + "Ljava/lang/Object;Ljava/lang/Object;)Z", false));
        code.add(new JumpInsnNode(Opcodes.IFNE, cont));
        code.add(new InsnNode(Opcodes.ICONST_0));
        code.add(new InsnNode(Opcodes.IRETURN));
        code.add(cont);
        return code;
    }
    static InsnList guardSuppressAudioPaused() {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "shouldSuppressAudioPaused", "()Z", false));
        code.add(new JumpInsnNode(Opcodes.IFEQ, cont));
        code.add(new InsnNode(Opcodes.RETURN));
        code.add(cont);
        return code;
    }
    static InsnList guardSmartphonePropertyConnected() {
        InsnList code = new InsnList();
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, CO_MA_SMARTPHONE,
                                   "getAddress", "()Ljava/lang/String;", false));
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new IntInsnNode(Opcodes.BIPUSH, 64));
        code.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, CO_MA_SMARTPHONE,
                                   "isConnected", "(I)Z", false));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "isSmartphonePropertyConnected",
                                   "(ZLjava/lang/String;Z)Z", false));
        return code;
    }
    static InsnList guardAttachedDelete() {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        String disc = ROOT + "device/TMDeviceControl$SM$BaseState$DiscoveredState";
        String base = ROOT + "device/TMDeviceControl$SM$BaseState";
        String sm = ROOT + "device/TMDeviceControl$SM";
        String ctrl = ROOT + "device/TMDeviceControl";
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, READY_FOR_CONNECT, "this$3", "L" + disc + ";"));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, disc, "access$2200",
                                   "(L" + disc + ";)L" + base + ";", false));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, base, "access$400",
                                   "(L" + base + ";)L" + sm + ";", false));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, sm, "access$500",
                                   "(L" + sm + ";)" + CONTROL, false));
        code.add(new InsnNode(Opcodes.DUP));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, ctrl, "access$700",
                                   "(" + CONTROL + ")" + DEVICE_MANAGER_IFACE, false));
        code.add(new InsnNode(Opcodes.SWAP));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "interceptAttachedDelete",
                                   "(" + DEVICE_MANAGER_IFACE + CONTROL + ")Z", false));
        code.add(new JumpInsnNode(Opcodes.IFEQ, cont));
        code.add(new InsnNode(Opcodes.RETURN));
        code.add(cont);
        return code;
    }
    /** TMDeviceControl.setConnectionStateByDSIState(int): observe(this, this.sm, state). */
    static InsnList observeDsiState() {
        InsnList code = new InsnList();
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, TM_CONTROL, "sm", STATE_MACHINE));
        code.add(new VarInsnNode(Opcodes.ILOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "observeDsiConnectionState",
                                   "(" + CONTROL + STATE_MACHINE + "I)V", false));
        return code;
    }
    /** TMDeviceControl.deviceDiscovered(PhysicalDevice): observe(this, this.sm, dev). */
    static InsnList observeDeviceDiscovered() {
        InsnList code = new InsnList();
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, TM_CONTROL, "sm", STATE_MACHINE));
        code.add(new VarInsnNode(Opcodes.ALOAD, 1));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "observeDeviceDiscovered",
                                   "(" + CONTROL + STATE_MACHINE + "Ljava/lang/Object;)V", false));
        return code;
    }
    /** ReadyForConnect.activate(): resume a live SI session instead of entering Connecting. */
    static InsnList guardReadyActivate() {
        InsnList code = new InsnList();
        LabelNode cont = new LabelNode();
        String disc = ROOT + "device/TMDeviceControl$SM$BaseState$DiscoveredState";
        String base = ROOT + "device/TMDeviceControl$SM$BaseState";
        String sm = ROOT + "device/TMDeviceControl$SM";
        code.add(new VarInsnNode(Opcodes.ALOAD, 0));
        code.add(new FieldInsnNode(Opcodes.GETFIELD, READY_FOR_CONNECT, "this$3", "L" + disc + ";"));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, disc, "access$2200",
                                   "(L" + disc + ";)L" + base + ";", false));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, base, "access$400",
                                   "(L" + base + ";)L" + sm + ";", false));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, sm, "access$500",
                                   "(L" + sm + ";)" + CONTROL, false));
        code.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, "interceptReadyActivate",
                                   "(" + CONTROL + ")Z", false));
        code.add(new JumpInsnNode(Opcodes.IFEQ, cont));
        code.add(new InsnNode(Opcodes.RETURN));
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
                    if (m.desc.endsWith(")Z")) {
                        removeForward(m.instructions, after, 4); // IFEQ + ICONST_0 + IRETURN + LabelNode
                    } else {
                        removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                    }
                } else if (call.name.equals("interceptManualActivation")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 2); // ALOAD 2 + INVOKESTATIC
                    removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                } else if (call.name.equals("allowDisconnectDevice")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 9); // 8 args + INVOKESTATIC
                    removeForward(m.instructions, after, 4); // IFNE + ICONST_0 + IRETURN + LabelNode
                } else if (call.name.equals("shouldSuppressAudioPaused")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 1); // INVOKESTATIC
                    removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                } else if (call.name.equals("activeForPhoneReminder")) {
                    m.instructions.remove(n.getPrevious()); // ALOAD 0 (listener)
                    m.instructions.set(n, new MethodInsnNode(Opcodes.INVOKEVIRTUAL, TM_DTO, "isActive", "()Z", false));
                    m.access &= ~Opcodes.ACC_SYNCHRONIZED;
                } else if (call.name.equals("isReminderListenerStopped")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 2); // ALOAD 0 + INVOKESTATIC
                    removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                } else if (call.name.equals("onReminderServiceStopped")) {
                    removeBackward(m.instructions, n, 3); // ALOAD 0 + GETFIELD service + INVOKESTATIC
                } else if (call.name.equals("isSmartphonePropertyConnected")) {
                    removeBackward(m.instructions, n, 6); // 5 stack insns + INVOKESTATIC
                } else if (call.name.equals("interceptAttachedDelete")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 9); // 8 stack insns + INVOKESTATIC
                    removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                } else if (call.name.equals("observeDsiConnectionState")
                        || call.name.equals("observeDeviceDiscovered")) {
                    removeBackward(m.instructions, n, 5); // ALOAD 0 + ALOAD 0 + GETFIELD sm + (ILOAD|ALOAD) 1 + INVOKESTATIC
                } else if (call.name.equals("interceptReadyActivate")) {
                    AbstractInsnNode after = n.getNext();
                    removeBackward(m.instructions, n, 6); // 5 stack insns + INVOKESTATIC
                    removeForward(m.instructions, after, 3); // IFEQ + RETURN + LabelNode
                } else if (call.name.equals("handleAlreadyActive")
                        || call.name.equals("handleLastModeSkipped")) {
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
        if (name.equals(LAST_MODE_TRACKER)) {
            return hash.equals("272287d1f5297ad3af94d161c64cc7f99945a1ddd700dfd0a50e419039dfa884") // US/EU
                || hash.equals("fff7610882894c092db110c281ab601e46997b108506565bd4da7d86196ec410") // CN MU1003
                || hash.equals("be55222ccbea6380b556f9a0adde86bec9f40339ea6b4501c56387e64101d44e"); // CN MU1404
        }
        if (name.equals(LAST_MODE_PREDICATE)) {
            return hash.equals("700dadb7aea999cc7fd48d79a0c3eeed7a8fec29d6be831a9aa7165da70c68ac") // US/EU/CN MU1003
                || hash.equals("e3e6123e0d557d46cdb7f273755958b372d644b7520375cd92312025d52e9912"); // CN MU1404
        }
        if (name.equals(INTER_APP)) {
            return hash.equals("6204e01727f32e3851e629f4a5780bdd55fabcf59613e936983ca9aa9bc62d4d") // US/EU/CN MU1003
                || hash.equals("399517c36637480c1088928a34c6bfab7311c2ad601c6952ec0052d31001607c"); // CN MU1404
        }
        if (name.equals(CARPLAY_PAUSE_ACTION)) {
            return hash.equals("81b0db857f5e372033669df864d0336cb305343b90d0481edbfc89ae467fd19a") // US/EU
                || hash.equals("511190c082112719785a2f1587d535dfeafcb784f6eb00364f4f437cbf33e7c4") // CN MU1003
                || hash.equals("f146cbdce9921973e108d67547c6d5a84fb4ac5f87129d8523f89c85c2d0efac"); // CN MU1404
        }
        if (name.equals(REMINDER_LISTENER)) {
            return hash.equals("7bc52d24c22b05707f951a40025ce1192e77e00de25fbe1467dec78640b57732") // EU MU1329, US MU1316, CN MU1003
                || hash.equals("ca5d0fbd54cc453ac7cad73174254435baa45d37c07bff41f8cecd5f2f0a5e84"); // CN MU1301, CN MU1404
        }
        if (name.equals(REMINDER_SERVICE_PROVIDER)) {
            return hash.equals("70355d2cc55c35c98d2a93dc1f76f8a44e98b510f56ec76a43221a2b52cc6c2a") // EU MU1329, US MU1316, CN MU1003
                || hash.equals("431845f4c9ca3201524a6a5fcaa18c8b296940359da90e0b875946639c2816cf"); // CN MU1301, CN MU1404
        }
        if (name.equals(CO_MA_SMARTPHONE)) {
            return hash.equals("2929970ccd486e6a5123a2f0e17d92db49234bdd1693c3cc6e30aa1abbfc9836") // US/EU/CN MU1003
                || hash.equals("f6bf5e14ce61b11ceb99d3e7582eae814566c0fb469abca7220fc5cbfedb2ef3"); // CN MU1404
        }
        if (name.equals(TM_CONTROL)) {
            return hash.equals("2eebf6ce070c45484aaed6f315f2ef3d721e9c5f472ee2af938665818015ed4d") // US/EU
                || hash.equals("fcdd072406ca30424574b7b44f423a80935b2fcbe23cc54a181ebc6adea3b9b2") // CN MU1003
                || hash.equals("7855d794818c87e4cdaee65da0d0369ec30444d0049c4c8709d9f9948c11c46d"); // CN MU1404
        }
        if (name.equals(READY_FOR_CONNECT)) {
            return hash.equals("c0163d81c7c8ec42c21e5f00c799995aa26b2e609b4992476ed44a22462730ab") // US/EU
                || hash.equals("8dc0348c79100435967cee48823bc35ad71f40695073da7a79ead2e697fc2862") // CN MU1003
                || hash.equals("3db568353839e5d2993a14cecbaa400bc13cda79d7a6af00843c61148af86cb1"); // CN MU1404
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
            expectedEdits = 4;
            for (MethodNode m : c.methods) {
                if (m.name.equals("setDisclaimerDevice") && m.desc.equals("(" + DEVICE + ")V")) {
                    m.instructions.insert(prepare(name, "prepareDisclaimer", DEVICE));
                    edits++;
                } else if (m.name.equals("readyForActivation") && m.desc.equals("(" + DEVICE + ")V")) {
                    m.instructions.insert(guardIgnorePolicy("shouldIgnoreNewDevicePopup"));
                    edits++;
                } else if (m.name.equals("requestUserDecision") && m.desc.equals("(" + DEVICE + ")V")) {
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
        } else if (name.equals(AUTO_ACTIVATOR) || name.equals(LAST_MODE_TRACKER)) {
            expectedEdits = 2;
            String deactivateHelper = name.equals(LAST_MODE_TRACKER)
                ? "handleLastModeSkipped" : "handleAlreadyActive";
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
                            repl.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY, deactivateHelper,
                                                       "(" + CONTROL + DEVICE + ")V", false));
                            m.instructions.insertBefore(n, repl);
                            m.instructions.remove(n);
                            edits++;
                        }
                    }
                }
            }
        } else if (name.equals(LAST_MODE_PREDICATE)) {
            expectedEdits = 1;
            for (MethodNode m : c.methods) {
                if (m.name.equals("apply") && m.desc.equals("(" + DEVICE + ")Z")) {
                    m.instructions.insert(guardIgnorePolicyBool("shouldIgnoreAutoActivation"));
                    edits++;
                }
            }
        } else if (name.equals(INTER_APP)) {
            expectedEdits = 1;
            for (MethodNode m : c.methods) {
                if (m.name.equals("tryToActivateDevice") && m.desc.equals("(" + TM_DEVICE_DTO + ")V")) {
                    for (AbstractInsnNode n : m.instructions.toArray()) {
                        if (n instanceof VarInsnNode && n.getOpcode() == Opcodes.ASTORE
                                && ((VarInsnNode)n).var == 2) {
                            m.instructions.insert(n, guardManualActivation());
                            edits++;
                            break;
                        }
                    }
                }
            }
        } else if (name.equals(CARPLAY_PAUSE_ACTION)) {
            expectedEdits = 1;
            for (MethodNode m : c.methods) {
                if (m.name.equals("execute") && m.desc.equals(PAUSE_EXECUTE_DESC)) {
                    m.instructions.insert(guardSuppressAudioPaused());
                    edits++;
                }
            }
        } else if (name.equals(REMINDER_LISTENER)) {
            expectedEdits = 2;
            for (MethodNode m : c.methods) {
                if (!m.name.equals("updateActiveDeviceState") || !m.desc.equals("(L" + TM_DTO + ";)V")) continue;
                // Serialize live policy refreshes with stock listener delivery (including access$602 + EPS update).
                m.access |= Opcodes.ACC_SYNCHRONIZED;
                // Abort late OSGi callbacks captured before WirelessChargingServiceProvider.stopService()
                // before either the stock setter or setExtendedPowerState() runs.
                InsnList stoppedGuard = new InsnList();
                LabelNode cont = new LabelNode();
                stoppedGuard.add(new VarInsnNode(Opcodes.ALOAD, 0));
                stoppedGuard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY,
                    "isReminderListenerStopped", "(L" + TM_LISTENER_BASE + ";)Z", false));
                stoppedGuard.add(new JumpInsnNode(Opcodes.IFEQ, cont));
                stoppedGuard.add(new InsnNode(Opcodes.RETURN));
                stoppedGuard.add(cont);
                m.instructions.insert(stoppedGuard);
                edits++;
                // Only the value stored by access$602. The diagnostic log still sees the real active state.
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode) || !(n.getNext() instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n, setter = (MethodInsnNode)n.getNext();
                    if (call.getOpcode() == Opcodes.INVOKEVIRTUAL && call.owner.equals(TM_DTO)
                            && call.name.equals("isActive") && call.desc.equals("()Z")
                            && setter.getOpcode() == Opcodes.INVOKESTATIC
                            && setter.owner.equals(REMINDER) && setter.name.equals("access$602")
                            && setter.desc.equals("(L" + REMINDER + ";Z)Z")) {
                        m.instructions.insertBefore(n, new VarInsnNode(Opcodes.ALOAD, 0));
                        m.instructions.set(n, new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY,
                            "activeForPhoneReminder", "(L" + TM_DTO + ";L" + TM_LISTENER_BASE + ";)Z", false));
                        edits++;
                    }
                }
            }
        } else if (name.equals(REMINDER_SERVICE_PROVIDER)) {
            expectedEdits = 1;
            for (MethodNode m : c.methods) {
                if (!m.name.equals("stopService") || !m.desc.equals("()V")) continue;
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (n.getOpcode() == Opcodes.RETURN) {
                        InsnList teardown = new InsnList();
                        teardown.add(new VarInsnNode(Opcodes.ALOAD, 0));
                        teardown.add(new FieldInsnNode(Opcodes.GETFIELD, REMINDER_SERVICE_PROVIDER,
                            "service", "Ljava/lang/Object;"));
                        teardown.add(new MethodInsnNode(Opcodes.INVOKESTATIC, POLICY,
                            "onReminderServiceStopped", "(Ljava/lang/Object;)V", false));
                        m.instructions.insertBefore(n, teardown);
                        edits++;
                    }
                }
            }
        } else if (name.equals(CO_MA_SMARTPHONE)) {
            expectedEdits = 1;
            for (MethodNode m : c.methods) {
                if (m.name.equals("getProperties") && m.desc.equals("()Lde/audi/atip/hmi/model/PropertyListCell;")) {
                    for (AbstractInsnNode n : m.instructions.toArray()) {
                        if (!(n instanceof FieldInsnNode)) continue;
                        FieldInsnNode f = (FieldInsnNode)n;
                        if (f.getOpcode() != Opcodes.GETFIELD || !f.owner.equals(CO_MA_SMARTPHONE)
                            || !f.name.equals("isAttached") || !f.desc.equals("Z")) continue;
                        AbstractInsnNode next = n.getNext();
                        AbstractInsnNode target = next != null ? next.getNext() : null;
                        if (next instanceof JumpInsnNode && next.getOpcode() == Opcodes.IFEQ
                            && target instanceof FieldInsnNode
                            && ((FieldInsnNode)target).name.equals("APPLE_CONNECTED")) {
                            m.instructions.insert(n, guardSmartphonePropertyConnected());
                            edits++;
                        }
                    }
                }
            }
        } else if (name.equals(READY_FOR_CONNECT)) {
            expectedEdits = 2;
            for (MethodNode m : c.methods) {
                if (m.name.equals("handleDelete") && m.desc.equals("()V")) {
                    m.instructions.insert(guardAttachedDelete());
                    edits++;
                } else if (m.name.equals("activate") && m.desc.equals("()V")) {
                    m.instructions.insert(guardReadyActivate());
                    edits++;
                }
            }
        } else if (name.equals(TM_CONTROL)) {
            expectedEdits = 2;
            for (MethodNode m : c.methods) {
                if (m.name.equals("setConnectionStateByDSIState") && m.desc.equals("(I)V")) {
                    m.instructions.insert(observeDsiState());
                    edits++;
                } else if (m.name.equals("deviceDiscovered")
                        && m.desc.equals("(L" + PHYSICAL + ";)V")) {
                    m.instructions.insert(observeDeviceDiscovered());
                    edits++;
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
            for (String name : new String[] {PHYSICAL, NEW_DEVICE, AUTO_ACTIVATOR,
                                             LAST_MODE_TRACKER, LAST_MODE_PREDICATE, INTER_APP,
                                             CARPLAY_PAUSE_ACTION, CO_MA_SMARTPHONE,
                                             READY_FOR_CONNECT, TM_CONTROL, REMINDER_LISTENER,
                                             REMINDER_SERVICE_PROVIDER}) {
                // Only skip if the stripped stock jar omits ReminderPopupHandler altogether;
                // an unknown hash on a present class fails loudly inside patch().
                if ((name.equals(REMINDER_LISTENER) || name.equals(REMINDER_SERVICE_PROVIDER))
                        && jar.getJarEntry(name + ".class") == null) continue;
                Path output = Paths.get(args[1], name + ".class");
                byte[] bytes = patch(name, read(jar, name));
                Files.createDirectories(output.getParent());
                Files.write(output, bytes);
                System.out.println("Transport UI hooks: " + name + " sha256=" + sha(bytes));
            }
        }
    }
}

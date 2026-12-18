import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Static bytecode patches for stock Audi SDS/BAP virtual-cockpit state handling:
 *  1. SDSHMIListener.handleIgnoreDialogStartTrigger(IZ)V:
 *     Suppress checkCombiState() (stale VC popup 9/12/13 + 3 s tempCombiTimer)
 *     when CarPlay is actively handling a steering-wheel PTT press (pttIgnore=true,
 *     pttBlocked != 5, CarPlay terminal-mode active).
 *  2. SDSHMIListener.resetTempCombiState(Z)V:
 *     Keep timer cancellation and internal tempCombiState cleanup, but skip
 *     setCombiState(...) while CarPlay Siri owns BAP SDS_State=14 ("External SDS").
 *  3. SDSAdapter.disablePTT(ZZB)V (US_MU1316 / EU_MU1329 only; CN already clean):
 *     Remove the stock early return `if (!disableStatus && !status) return;` before
 *     updateSDSCombiState(!disableStatus, topDisabler), which permanently latched
 *     tempCombiState=12 (APS/OPS/RVC unavailable) after parking assist exited.
 *  4. SDSHMIListener.updateStatusExternalSDS(Z)V (US_MU1316 only; shared US/ER/JP JAR):
 *     Stock EU_MU1329 additionally calls SDSModelAccess.setRecognizer(1) after
 *     setSDSStatus(9) and setRecognizer(0) after setSDSStatus(0). Guard both calls
 *     behind TerminalModeSDSHandler.shouldUpdateExternalRecognizer() (driven by
 *     SDS_EXT_RECOGNIZER=1 on ER units) so US/JP keep stock MU1316 behavior while
 *     EU preserves ChoiceModel 324 updates without shipping a separate 800 KB JAR. */
public final class SDSCombiPatch {
    private static final String SDS_HMI = "de/audi/app/sdsmanager/SDSHMIListener";
    private static final String SDS_ADAPTER = "de/audi/app/sdsmanager/apps/SDSAdapter";
    private static final String SDS_MODEL_ACCESS = "de/audi/app/sdsmanager/SDSModelAccess";
    private static final String APP_SDS_MGR = "de/audi/app/sdsmanager/AppSDSManager";
    private static final String TM_SDS_IFACE =
        "de/audi/app/sdsmanager/apps/terminalmode/ITerminalModeSDSHandler";
    private static final String TM_SDS_HANDLER =
        "de/audi/app/sdsmanager/apps/terminalmode/TerminalModeSDSHandler";

    private static final String HASH_HMI_US_1316 =
        "7faa974a940b48a76558d62530c258b30df0fff6ede2af77ab8dea9f3ae067d4";
    private static final String HASH_HMI_EU_1329 =
        "cefab610cab53814bdc7b8efd8ba2811b0855a220f4f8043e910288ea2ba2669";
    private static final String HASH_HMI_CN_1003 =
        "cd8d70f12d8c3713aa2a4abcfc3d7680f87b0d9c68994cc6ffc4e48eb8cfc93e";
    private static final String HASH_HMI_CN_1404 =
        "9f95bbd011feee8c24bebe19fe9d4dfd0cf51a395113743b49fa7194432628fa";

    private static final String HASH_ADAPTER_US_EU =
        "890eb8b891492f4485e2fc1d8e9899e243dd051f3acf7a2bfb118c38ca5ee27f";
    private static final String HASH_ADAPTER_CN_1003 =
        "281add35c3b01c928a70f15517318d78336ae0a65be43e3162d80bbf9ab47817";
    private static final String HASH_ADAPTER_CN_1404 =
        "3e35e96e0e1b32a5f9b2ba2391a3a56dbb212695c6fdb3e805989431ade4bd8b";

    private static AbstractInsnNode nextOpcode(AbstractInsnNode n) {
        AbstractInsnNode cur = n != null ? n.getNext() : null;
        while (cur != null && cur.getOpcode() < 0) cur = cur.getNext();
        return cur;
    }

    private static AbstractInsnNode prevOpcode(AbstractInsnNode n) {
        AbstractInsnNode cur = n != null ? n.getPrevious() : null;
        while (cur != null && cur.getOpcode() < 0) cur = cur.getPrevious();
        return cur;
    }

    static boolean hmiHashKnown(String hash) {
        return hash.equals(HASH_HMI_US_1316)
            || hash.equals(HASH_HMI_EU_1329)
            || hash.equals(HASH_HMI_CN_1003)
            || hash.equals(HASH_HMI_CN_1404);
    }

    static boolean adapterHashKnown(String hash) {
        return hash.equals(HASH_ADAPTER_US_EU)
            || hash.equals(HASH_ADAPTER_CN_1003)
            || hash.equals(HASH_ADAPTER_CN_1404);
    }

    static boolean adapterNeedsPatch(String hash) {
        return hash.equals(HASH_ADAPTER_US_EU);
    }

    static byte[] patchSdsHmiListener(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(hmiHashKnown(hash),
            "Unrecognized SDSHMIListener class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(SDS_HMI), "Wrong SDSHMIListener class name");
        c.version = Opcodes.V1_4;

        int ignoreEdits = 0;
        int resetEdits = 0;
        int recogEdits = 0;
        boolean patchExtRecog = hash.equals(HASH_HMI_US_1316);
        for (MethodNode m : c.methods) {
            if (m.name.equals("handleIgnoreDialogStartTrigger") && m.desc.equals("(IZ)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESPECIAL
                            || !call.owner.equals(SDS_HMI)
                            || !call.name.equals("checkCombiState")
                            || !call.desc.equals("()V")) {
                        continue;
                    }
                    AbstractInsnNode aload0 = prevOpcode(call);
                    TransportDevicePatch.require(aload0 instanceof VarInsnNode
                            && aload0.getOpcode() == Opcodes.ALOAD
                            && ((VarInsnNode)aload0).var == 0,
                        "Expected ALOAD 0 before SDSHMIListener.checkCombiState");
                    LabelNode skip = new LabelNode();
                    InsnList guard = new InsnList();
                    guard.add(new VarInsnNode(Opcodes.ILOAD, 2));
                    guard.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    guard.add(new FieldInsnNode(Opcodes.GETFIELD, SDS_HMI, "sdsManager",
                        "L" + APP_SDS_MGR + ";"));
                    guard.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, APP_SDS_MGR,
                        "getPTTBlocked", "()B", false));
                    guard.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    guard.add(new FieldInsnNode(Opcodes.GETFIELD, SDS_HMI, "terminalModeSDSHandler",
                        "L" + TM_SDS_IFACE + ";"));
                    guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                        "shouldSuppressCombiCheck",
                        "(ZBL" + TM_SDS_IFACE + ";)Z", false));
                    guard.add(new JumpInsnNode(Opcodes.IFNE, skip));
                    m.instructions.insertBefore(aload0, guard);
                    m.instructions.insert(call, skip);
                    ignoreEdits++;
                }
            } else if (m.name.equals("resetTempCombiState") && m.desc.equals("(Z)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESPECIAL
                            || !call.owner.equals(SDS_HMI)
                            || !call.name.equals("setCombiState")
                            || !call.desc.equals("(I)V")) {
                        continue;
                    }
                    AbstractInsnNode prevNode = call.getPrevious();
                    AbstractInsnNode after = nextOpcode(call);
                    TransportDevicePatch.require(prevNode instanceof LabelNode
                            && after != null && after.getOpcode() == Opcodes.RETURN,
                        "Expected merge label before setCombiState(I)V and RETURN after in resetTempCombiState");
                    /* Operand stack at `call` is [this, targetState] for both enable=true (6)
                     * and enable=false (prevTemp).  When Siri owns BAP SDS_State=14, update
                     * this.combiState directly (consuming [this, targetState]) and return
                     * without calling setCombiState -> combiService.updateSDSState(6). */
                    LabelNode apply = new LabelNode();
                    InsnList guard = new InsnList();
                    guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                        "shouldSuppressCombiReset", "()Z", false));
                    guard.add(new JumpInsnNode(Opcodes.IFEQ, apply));
                    guard.add(new FieldInsnNode(Opcodes.PUTFIELD, SDS_HMI, "combiState", "I"));
                    guard.add(new InsnNode(Opcodes.RETURN));
                    guard.add(apply);
                    m.instructions.insertBefore(call, guard);
                    resetEdits++;
                }
            } else if (patchExtRecog
                    && m.name.equals("updateStatusExternalSDS") && m.desc.equals("(Z)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESTATIC
                            || !call.owner.equals(SDS_MODEL_ACCESS)
                            || !call.name.equals("setSDSStatus")
                            || !call.desc.equals("(I)V")) {
                        continue;
                    }
                    AbstractInsnNode arg = prevOpcode(call);
                    int recogOpcode;
                    if (arg instanceof IntInsnNode && arg.getOpcode() == Opcodes.BIPUSH
                            && ((IntInsnNode)arg).operand == 9) {
                        recogOpcode = Opcodes.ICONST_1;
                    } else if (arg != null && arg.getOpcode() == Opcodes.ICONST_0) {
                        recogOpcode = Opcodes.ICONST_0;
                    } else {
                        continue;
                    }
                    LabelNode skip = new LabelNode();
                    InsnList guard = new InsnList();
                    guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                        "shouldUpdateExternalRecognizer", "()Z", false));
                    guard.add(new JumpInsnNode(Opcodes.IFEQ, skip));
                    guard.add(new InsnNode(recogOpcode));
                    guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, SDS_MODEL_ACCESS,
                        "setRecognizer", "(I)V", false));
                    guard.add(skip);
                    m.instructions.insert(call, guard);
                    recogEdits++;
                }
            }
        }
        TransportDevicePatch.require(ignoreEdits == 1,
            "Expected 1 checkCombiState() in handleIgnoreDialogStartTrigger, got " + ignoreEdits);
        TransportDevicePatch.require(resetEdits == 1,
            "Expected 1 setCombiState() in resetTempCombiState, got " + resetEdits);
        TransportDevicePatch.require(!patchExtRecog || recogEdits == 2,
            "Expected 2 setRecognizer guards in updateStatusExternalSDS, got " + recogEdits);

        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifySdsHmiPreserved(input, result, patchExtRecog ? 2 : 0);
        return result;
    }

    static byte[] patchSdsAdapter(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(adapterHashKnown(hash),
            "Unrecognized SDSAdapter class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(SDS_ADAPTER), "Wrong SDSAdapter class name");
        c.version = Opcodes.V1_4;

        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("disablePTT") || !m.desc.equals("(ZZB)V")) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.getOpcode() != Opcodes.INVOKEVIRTUAL
                        || !call.owner.equals(APP_SDS_MGR)
                        || !call.name.equals("setPttBlocked")
                        || !call.desc.equals("(B)V")) {
                    continue;
                }
                AbstractInsnNode n1 = nextOpcode(call);
                if (!adapterNeedsPatch(hash)) {
                    TransportDevicePatch.require(n1 instanceof VarInsnNode
                            && n1.getOpcode() == Opcodes.ALOAD
                            && ((VarInsnNode)n1).var == 0,
                        "Expected CN SDSAdapter.disablePTT to proceed directly to updateSDSCombiState");
                    return null;
                }
                AbstractInsnNode n2 = nextOpcode(n1);
                AbstractInsnNode n3 = nextOpcode(n2);
                AbstractInsnNode n4 = nextOpcode(n3);
                AbstractInsnNode n5 = nextOpcode(n4);
                AbstractInsnNode after = nextOpcode(n5);
                TransportDevicePatch.require(n1 instanceof VarInsnNode
                        && n1.getOpcode() == Opcodes.ILOAD && ((VarInsnNode)n1).var == 6
                        && n2 instanceof JumpInsnNode && n2.getOpcode() == Opcodes.IFNE
                        && n3 instanceof VarInsnNode
                        && n3.getOpcode() == Opcodes.ILOAD && ((VarInsnNode)n3).var == 1
                        && n4 instanceof JumpInsnNode && n4.getOpcode() == Opcodes.IFNE
                        && n5 != null && n5.getOpcode() == Opcodes.RETURN
                        && ((JumpInsnNode)n2).label == ((JumpInsnNode)n4).label
                        && nextOpcode(((JumpInsnNode)n2).label) == after
                        && after instanceof VarInsnNode
                        && after.getOpcode() == Opcodes.ALOAD && ((VarInsnNode)after).var == 0,
                    "Unexpected early-return sequence in SDSAdapter.disablePTT");
                m.instructions.remove(n1);
                m.instructions.remove(n2);
                m.instructions.remove(n3);
                m.instructions.remove(n4);
                m.instructions.remove(n5);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 early-return removal in SDSAdapter.disablePTT, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifySdsAdapterPreserved(input, result);
        return result;
    }

    static void verifySdsHmiPreserved(byte[] input, byte[] output, int expectedRecog) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int ignoreReverted = 0;
        int resetReverted = 0;
        int recogReverted = 0;
        for (MethodNode m : changed.methods) {
            if (m.name.equals("handleIgnoreDialogStartTrigger") && m.desc.equals("(IZ)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESTATIC
                            || !call.owner.equals(TM_SDS_HANDLER)
                            || !call.name.equals("shouldSuppressCombiCheck")) {
                        continue;
                    }
                    AbstractInsnNode p6 = prevOpcode(call);
                    AbstractInsnNode p5 = prevOpcode(p6);
                    AbstractInsnNode p4 = prevOpcode(p5);
                    AbstractInsnNode p3 = prevOpcode(p4);
                    AbstractInsnNode p2 = prevOpcode(p3);
                    AbstractInsnNode p1 = prevOpcode(p2);
                    AbstractInsnNode jump = nextOpcode(call);
                    TransportDevicePatch.require(p1 != null && jump instanceof JumpInsnNode
                            && jump.getOpcode() == Opcodes.IFNE,
                        "Reverse-check failed on handleIgnoreDialogStartTrigger guard");
                    AbstractInsnNode[] remove = new AbstractInsnNode[] {
                        p1, p2, p3, p4, p5, p6, call, jump
                    };
                    for (AbstractInsnNode r : remove) m.instructions.remove(r);
                    ignoreReverted++;
                }
            } else if (m.name.equals("resetTempCombiState") && m.desc.equals("(Z)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESTATIC
                            || !call.owner.equals(TM_SDS_HANDLER)
                            || !call.name.equals("shouldSuppressCombiReset")) {
                        continue;
                    }
                    AbstractInsnNode jump = nextOpcode(call);
                    AbstractInsnNode putf = nextOpcode(jump);
                    AbstractInsnNode ret = nextOpcode(putf);
                    TransportDevicePatch.require(jump instanceof JumpInsnNode
                            && jump.getOpcode() == Opcodes.IFEQ
                            && putf instanceof FieldInsnNode
                            && putf.getOpcode() == Opcodes.PUTFIELD
                            && ((FieldInsnNode)putf).name.equals("combiState")
                            && ret != null && ret.getOpcode() == Opcodes.RETURN,
                        "Reverse-check failed on resetTempCombiState guard");
                    m.instructions.remove(call);
                    m.instructions.remove(jump);
                    m.instructions.remove(putf);
                    m.instructions.remove(ret);
                    resetReverted++;
                }
            } else if (expectedRecog > 0
                    && m.name.equals("updateStatusExternalSDS") && m.desc.equals("(Z)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESTATIC
                            || !call.owner.equals(TM_SDS_HANDLER)
                            || !call.name.equals("shouldUpdateExternalRecognizer")) {
                        continue;
                    }
                    AbstractInsnNode setStatus = prevOpcode(call);
                    AbstractInsnNode statusArg = prevOpcode(setStatus);
                    AbstractInsnNode jump = nextOpcode(call);
                    AbstractInsnNode val = nextOpcode(jump);
                    AbstractInsnNode set = nextOpcode(val);
                    int expectedVal = (statusArg instanceof IntInsnNode
                            && statusArg.getOpcode() == Opcodes.BIPUSH
                            && ((IntInsnNode)statusArg).operand == 9)
                        ? Opcodes.ICONST_1
                        : (statusArg != null && statusArg.getOpcode() == Opcodes.ICONST_0)
                            ? Opcodes.ICONST_0 : -1;
                    TransportDevicePatch.require(setStatus instanceof MethodInsnNode
                            && ((MethodInsnNode)setStatus).owner.equals(SDS_MODEL_ACCESS)
                            && ((MethodInsnNode)setStatus).name.equals("setSDSStatus")
                            && expectedVal != -1
                            && jump instanceof JumpInsnNode
                            && jump.getOpcode() == Opcodes.IFEQ
                            && val != null
                            && val.getOpcode() == expectedVal
                            && set instanceof MethodInsnNode
                            && set.getOpcode() == Opcodes.INVOKESTATIC
                            && ((MethodInsnNode)set).owner.equals(SDS_MODEL_ACCESS)
                            && ((MethodInsnNode)set).name.equals("setRecognizer"),
                        "Reverse-check failed on updateStatusExternalSDS guard");
                    m.instructions.remove(call);
                    m.instructions.remove(jump);
                    m.instructions.remove(val);
                    m.instructions.remove(set);
                    recogReverted++;
                }
            }
        }
        TransportDevicePatch.require(ignoreReverted == 1 && resetReverted == 1
                && recogReverted == expectedRecog,
            "Reverse-check failed on SDSHMIListener: ignore=" + ignoreReverted
                + " reset=" + resetReverted + " recog=" + recogReverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside SDSHMIListener hooks");
    }

    static void verifySdsAdapterPreserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = 0;
        for (MethodNode m : changed.methods) {
            if (!m.name.equals("disablePTT") || !m.desc.equals("(ZZB)V")) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.getOpcode() != Opcodes.INVOKEVIRTUAL
                        || !call.owner.equals(APP_SDS_MGR)
                        || !call.name.equals("setPttBlocked")) {
                    continue;
                }
                AbstractInsnNode after = nextOpcode(call);
                LabelNode target = new LabelNode();
                InsnList restored = new InsnList();
                restored.add(new VarInsnNode(Opcodes.ILOAD, 6));
                restored.add(new JumpInsnNode(Opcodes.IFNE, target));
                restored.add(new VarInsnNode(Opcodes.ILOAD, 1));
                restored.add(new JumpInsnNode(Opcodes.IFNE, target));
                restored.add(new InsnNode(Opcodes.RETURN));
                restored.add(target);
                m.instructions.insertBefore(after, restored);
                reverted++;
            }
        }
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on SDSAdapter.disablePTT: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside SDSAdapter.disablePTT");
    }

    public static void main(String[] args) throws Exception {
        TransportDevicePatch.require(args.length == 2,
            "usage: SDSCombiPatch <stock-jar> <output-classes-dir>");
        Path outDir = Paths.get(args[1]);
        try (JarFile jar = new JarFile(args[0])) {
            byte[] hmiOut = patchSdsHmiListener(TransportDevicePatch.read(jar, SDS_HMI));
            Path hmiDest = outDir.resolve(SDS_HMI + ".class");
            Files.createDirectories(hmiDest.getParent());
            Files.write(hmiDest, hmiOut);

            byte[] adapterOut = patchSdsAdapter(TransportDevicePatch.read(jar, SDS_ADAPTER));
            if (adapterOut != null) {
                Path adapterDest = outDir.resolve(SDS_ADAPTER + ".class");
                Files.createDirectories(adapterDest.getParent());
                Files.write(adapterDest, adapterOut);
            }
        }
    }
}

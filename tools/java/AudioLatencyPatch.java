import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Route CarPlay TMAudioConnection.SPEECH (152) and TMAudioConnection.PHONE (151)
 * output requests through RequestAudioConnectionWithoutSync (matching stock
 * ANNOUNCEMENT), and order PHONE (WithoutSync) before PHONE_INPUT (163, synced)
 * in StateHandlerImpl$4 so StateHandlerImpl$6 and StateHandlerImpl$4 start
 * output and mic route 26->23 concurrently instead of blocking ~350-450ms in
 * series. Android Auto and all other stock paths remain unchanged. */
public final class AudioLatencyPatch {
    private static final String AUDIO_MANAGER = "de/audi/app/terminalmode/audio/AudioManager";
    private static final String AUDIO_MANAGER_3 = "de/audi/app/terminalmode/audio/AudioManager$3";
    private static final String AUDIO_FOCUS_CLIENT_1 =
        "de/audi/app/terminalmode/audio/AudioManager$AudioFocusClient$1";
    private static final String AUDIO_FOCUS_CLIENT =
        "de/audi/app/terminalmode/audio/AudioManager$AudioFocusClient";
    private static final String FOCUS_POLICY = "com/luka/carplay/core/CarPlayAudioFocusPolicy";
    private static final String ICONTEXT_DESC = "Lde/audi/app/terminalmode/IContext;";
    private static final String IAUDIOMGR_DESC = "Lde/audi/app/terminalmode/audio/IAudioManager;";
    private static final String IAUDIOFOCUSMGR_DESC = "Lde/audi/atip/audio/IAudioFocusManager;";
    private static final String STATE_HANDLER_4 =
        "de/audi/app/terminalmode/statemachine/StateHandlerImpl$4";
    private static final String TM_CONN = "de/audi/app/terminalmode/audio/TMAudioConnection";
    private static final String TM_CONN_DESC = "L" + TM_CONN + ";";
    private static final String REQ_NO_SYNC =
        "de/audi/app/terminalmode/statemachine/commands/RequestAudioConnectionWithoutSync";
    private static final String CREATE_DESC =
        "(" + TM_CONN_DESC + "Z)Lde/audi/tghu/command/Command;";
    private static final String SH4_EXECUTE_DESC =
        "(Lde/audi/tghu/command/CommandList;"
        + "Lde/audi/app/terminalmode/statemachine/TMState;"
        + "Lde/audi/app/terminalmode/statemachine/IRequestor;J)V";

    private static AbstractInsnNode nextOpcode(AbstractInsnNode n) {
        AbstractInsnNode cur = n != null ? n.getNext() : null;
        while (cur != null && cur.getOpcode() < 0) cur = cur.getNext();
        return cur;
    }

    private static AbstractInsnNode firstOpcode(MethodNode m) {
        AbstractInsnNode cur = m.instructions.getFirst();
        while (cur != null && cur.getOpcode() < 0) cur = cur.getNext();
        return cur;
    }

    static boolean hashKnown(String hash) {
        return hash.equals("724438c2b727452f3d422c48ffc76866f2e7b639ca26538283fe5c4780a9549c") // US/EU/CN MU1003
            || hash.equals("ccef46ed72d8493e5f088e3ea5232799c6b79ae2b32cec4c6a0facee3fcc56cd"); // CN MU1404
    }

    static boolean audioManager3HashKnown(String hash) {
        return hash.equals("f9c6c6f5e23ffc84240624a3b6b4c8f55f3517af686473835d99325c9208e537") // US/EU/CN MU1003
            || hash.equals("15c0b668b0efccefeddb88d69092a8bf648f5c515fd9d5f6f4ac78ad5b7f92ed"); // CN MU1404
    }

    static boolean audioFocusClient1HashKnown(String hash) {
        return hash.equals("629f6c9a2458295606e484a5745445be25ac8a0494c2f829c338d294389390d0") // US/EU/CN MU1003
            || hash.equals("8df54528bae5f56eda5daac030bc0561134afa27c16e055d2bed86f3649f6bec"); // CN MU1404
    }

    static boolean stateHandler4HashKnown(String hash) {
        return hash.equals("30bc4c80cda7581a416b343ae2ccb7cd39a93cf4e5735ca8df56e54a7fabb45f") // US/EU/CN MU1003
            || hash.equals("b80d1b9270f5bfeafa3236f4a4ccc86d827977a2e08024be692307b455dd0c6d"); // CN MU1404
    }

    private static void addConnCheck(InsnList list, String connField, int jumpOpcode, LabelNode target) {
        list.add(new FieldInsnNode(Opcodes.GETSTATIC, TM_CONN, connField, TM_CONN_DESC));
        list.add(new VarInsnNode(Opcodes.ALOAD, 1));
        list.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, TM_CONN, "is",
            "(Ljava/lang/Object;)Z", false));
        list.add(new JumpInsnNode(jumpOpcode, target));
    }

    static byte[] patch(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(hashKnown(hash),
            "Unrecognized AudioManager class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(AUDIO_MANAGER), "Wrong class name");
        c.version = Opcodes.V1_4;
        int edits = 0;
        int initEdits = 0;
        int deinitEdits = 0;
        for (MethodNode m : c.methods) {
            if (m.name.equals("init") && m.desc.equals("()V")) {
                AbstractInsnNode first = firstOpcode(m);
                TransportDevicePatch.require(first != null, "Empty AudioManager.init()");
                InsnList hook = new InsnList();
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, AUDIO_MANAGER, "context", ICONTEXT_DESC));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, FOCUS_POLICY,
                    "onAudioManagerInit", "(" + ICONTEXT_DESC + IAUDIOMGR_DESC + ")V", false));
                m.instructions.insertBefore(first, hook);
                initEdits++;
                continue;
            }
            if (m.name.equals("deinit") && m.desc.equals("()V")) {
                AbstractInsnNode first = firstOpcode(m);
                TransportDevicePatch.require(first != null, "Empty AudioManager.deinit()");
                m.instructions.insertBefore(first, new MethodInsnNode(Opcodes.INVOKESTATIC, FOCUS_POLICY,
                    "onAudioManagerDeinit", "()V", false));
                deinitEdits++;
                continue;
            }
            if (!m.name.equals("createAudioConnectionRequest") || !m.desc.equals(CREATE_DESC)) {
                continue;
            }
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof FieldInsnNode)) continue;
                FieldInsnNode f = (FieldInsnNode)n;
                if (f.getOpcode() != Opcodes.GETSTATIC
                        || !f.owner.equals(TM_CONN)
                        || !f.name.equals("ANNOUNCEMENT")
                        || !f.desc.equals(TM_CONN_DESC)) {
                    continue;
                }
                AbstractInsnNode load = nextOpcode(f);
                AbstractInsnNode invoke = nextOpcode(load);
                AbstractInsnNode jump = nextOpcode(invoke);
                AbstractInsnNode next = nextOpcode(jump);
                TransportDevicePatch.require(load instanceof VarInsnNode
                        && load.getOpcode() == Opcodes.ALOAD
                        && ((VarInsnNode)load).var == 1,
                    "Unexpected conn load before TMAudioConnection.is");
                TransportDevicePatch.require(invoke instanceof MethodInsnNode
                        && invoke.getOpcode() == Opcodes.INVOKEVIRTUAL
                        && ((MethodInsnNode)invoke).owner.equals(TM_CONN)
                        && ((MethodInsnNode)invoke).name.equals("is"),
                    "Unexpected method check after ANNOUNCEMENT");
                TransportDevicePatch.require(jump instanceof JumpInsnNode
                        && jump.getOpcode() == Opcodes.IFEQ,
                    "Unexpected branch after ANNOUNCEMENT.is");
                TransportDevicePatch.require(next instanceof TypeInsnNode
                        && next.getOpcode() == Opcodes.NEW
                        && ((TypeInsnNode)next).desc.equals(REQ_NO_SYNC),
                    "Expected RequestAudioConnectionWithoutSync target");

                JumpInsnNode origEq = (JumpInsnNode)jump;
                LabelNode failLabel = origEq.label;
                LabelNode withoutSync = new LabelNode();

                InsnList insert = new InsnList();
                addConnCheck(insert, "SPEECH", Opcodes.IFNE, withoutSync);
                addConnCheck(insert, "PHONE", Opcodes.IFEQ, failLabel);
                insert.add(withoutSync);

                m.instructions.set(origEq, new JumpInsnNode(Opcodes.IFNE, withoutSync));
                m.instructions.insertBefore(next, insert);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 CarPlay ANNOUNCEMENT check in AudioManager.createAudioConnectionRequest, got " + edits);
        TransportDevicePatch.require(initEdits == 1,
            "Expected 1 AudioManager.init()V, got " + initEdits);
        TransportDevicePatch.require(deinitEdits == 1,
            "Expected 1 AudioManager.deinit()V, got " + deinitEdits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyPreserved(input, result);
        return result;
    }

    static byte[] patchAudioManager3(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(audioManager3HashKnown(hash),
            "Unrecognized AudioManager$3 class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(AUDIO_MANAGER_3), "Wrong AudioManager$3 class name");
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("addingService")
                    || !m.desc.equals("(Lorg/osgi/framework/ServiceReference;)Ljava/lang/Object;")) {
                continue;
            }
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() == Opcodes.ARETURN) {
                    InsnList hook = new InsnList();
                    hook.add(new InsnNode(Opcodes.DUP));
                    hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    hook.add(new FieldInsnNode(Opcodes.GETFIELD, AUDIO_MANAGER_3, "this$0",
                        "L" + AUDIO_MANAGER + ";"));
                    hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, FOCUS_POLICY,
                        "onAudioFocusManagerBound",
                        "(" + IAUDIOFOCUSMGR_DESC + IAUDIOMGR_DESC + ")V", false));
                    m.instructions.insertBefore(n, hook);
                    edits++;
                }
            }
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 ARETURN in AudioManager$3.addingService, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyAudioManager3Preserved(input, result);
        return result;
    }

    static byte[] patchAudioFocusClient1(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(audioFocusClient1HashKnown(hash),
            "Unrecognized AudioManager$AudioFocusClient$1 class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(AUDIO_FOCUS_CLIENT_1),
            "Wrong AudioManager$AudioFocusClient$1 class name");
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("run") || !m.desc.equals("()V")) {
                continue;
            }
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() != Opcodes.RETURN) continue;
                AbstractInsnNode prev = n.getPrevious();
                while (prev != null && prev.getOpcode() < 0) prev = prev.getPrevious();
                if (!(prev instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)prev;
                if (!call.owner.equals(AUDIO_FOCUS_CLIENT) || !call.name.equals("access$2600")) {
                    continue;
                }
                InsnList hook = new InsnList();
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, AUDIO_FOCUS_CLIENT_1, "val$pAppId", "I"));
                hook.add(new VarInsnNode(Opcodes.ILOAD, 1));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, AUDIO_FOCUS_CLIENT_1, "this$1",
                    "L" + AUDIO_FOCUS_CLIENT + ";"));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, AUDIO_FOCUS_CLIENT, "access$2200",
                    "(L" + AUDIO_FOCUS_CLIENT + ";)L" + AUDIO_MANAGER + ";", false));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, FOCUS_POLICY,
                    "onAudioFocusChanged", "(IZ" + IAUDIOMGR_DESC + ")V", false));
                m.instructions.insertBefore(n, hook);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 terminal-0 RETURN after access$2600 in AudioFocusClient$1.run, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyAudioFocusClient1Preserved(input, result);
        return result;
    }

    static byte[] patchStateHandler4(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(stateHandler4HashKnown(hash),
            "Unrecognized StateHandlerImpl$4 class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(STATE_HANDLER_4), "Wrong StateHandlerImpl$4 class name");
        c.version = Opcodes.V1_4;
        int swapped = swapPhoneOrderInExecute(c, "PHONE_INPUT", "PHONE");
        TransportDevicePatch.require(swapped == 1,
            "Expected 1 PHONE_INPUT -> PHONE pair in StateHandlerImpl$4.execute, got " + swapped);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyStateHandler4Preserved(input, result);
        return result;
    }

    private static int swapPhoneOrderInExecute(ClassNode c, String expectedFirst, String expectedSecond) {
        int pairs = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("execute") || !m.desc.equals(SH4_EXECUTE_DESC)) {
                continue;
            }
            FieldInsnNode first = null, second = null;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof FieldInsnNode)) continue;
                FieldInsnNode f = (FieldInsnNode)n;
                if (f.getOpcode() != Opcodes.GETSTATIC
                        || !f.owner.equals(TM_CONN)
                        || !f.desc.equals(TM_CONN_DESC)) {
                    continue;
                }
                if (first == null) first = f;
                else if (second == null) second = f;
                else TransportDevicePatch.require(false,
                    "Unexpected 3rd TMAudioConnection field in StateHandlerImpl$4.execute");
            }
            TransportDevicePatch.require(first != null && second != null
                    && first.name.equals(expectedFirst) && second.name.equals(expectedSecond),
                "Unexpected TMAudioConnection order in StateHandlerImpl$4.execute: "
                    + (first != null ? first.name : "null") + " -> "
                    + (second != null ? second.name : "null"));
            first.name = expectedSecond;
            second.name = expectedFirst;
            pairs++;
        }
        return pairs;
    }

    static void verifyPreserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = 0;
        int initReverted = 0;
        int deinitReverted = 0;
        for (MethodNode m : changed.methods) {
            if (m.name.equals("init") && m.desc.equals("()V")) {
                AbstractInsnNode n1 = firstOpcode(m);
                AbstractInsnNode n2 = nextOpcode(n1);
                AbstractInsnNode n3 = nextOpcode(n2);
                AbstractInsnNode n4 = nextOpcode(n3);
                if (n1 instanceof VarInsnNode && n1.getOpcode() == Opcodes.ALOAD
                        && ((VarInsnNode)n1).var == 0
                        && n2 instanceof FieldInsnNode && ((FieldInsnNode)n2).name.equals("context")
                        && n3 instanceof VarInsnNode && n3.getOpcode() == Opcodes.ALOAD
                        && ((VarInsnNode)n3).var == 0
                        && n4 instanceof MethodInsnNode && ((MethodInsnNode)n4).owner.equals(FOCUS_POLICY)
                        && ((MethodInsnNode)n4).name.equals("onAudioManagerInit")) {
                    m.instructions.remove(n1);
                    m.instructions.remove(n2);
                    m.instructions.remove(n3);
                    m.instructions.remove(n4);
                    initReverted++;
                }
                continue;
            }
            if (m.name.equals("deinit") && m.desc.equals("()V")) {
                AbstractInsnNode n1 = firstOpcode(m);
                if (n1 instanceof MethodInsnNode && ((MethodInsnNode)n1).owner.equals(FOCUS_POLICY)
                        && ((MethodInsnNode)n1).name.equals("onAudioManagerDeinit")) {
                    m.instructions.remove(n1);
                    deinitReverted++;
                }
                continue;
            }
            if (!m.name.equals("createAudioConnectionRequest") || !m.desc.equals(CREATE_DESC)) {
                continue;
            }
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof FieldInsnNode)) continue;
                FieldInsnNode f = (FieldInsnNode)n;
                if (f.getOpcode() != Opcodes.GETSTATIC || !f.owner.equals(TM_CONN)
                        || !f.name.equals("ANNOUNCEMENT")) {
                    continue;
                }
                AbstractInsnNode load = nextOpcode(f);
                AbstractInsnNode invoke = nextOpcode(load);
                AbstractInsnNode branch = nextOpcode(invoke);
                AbstractInsnNode speechField = nextOpcode(branch);
                AbstractInsnNode speechLoad = nextOpcode(speechField);
                AbstractInsnNode speechInvoke = nextOpcode(speechLoad);
                AbstractInsnNode speechBranch = nextOpcode(speechInvoke);
                AbstractInsnNode phoneField = nextOpcode(speechBranch);
                AbstractInsnNode phoneLoad = nextOpcode(phoneField);
                AbstractInsnNode phoneInvoke = nextOpcode(phoneLoad);
                AbstractInsnNode phoneBranch = nextOpcode(phoneInvoke);
                if (branch instanceof JumpInsnNode && branch.getOpcode() == Opcodes.IFNE
                        && speechField instanceof FieldInsnNode
                        && ((FieldInsnNode)speechField).name.equals("SPEECH")
                        && speechBranch instanceof JumpInsnNode
                        && speechBranch.getOpcode() == Opcodes.IFNE
                        && phoneField instanceof FieldInsnNode
                        && ((FieldInsnNode)phoneField).name.equals("PHONE")
                        && phoneBranch instanceof JumpInsnNode
                        && phoneBranch.getOpcode() == Opcodes.IFEQ) {
                    LabelNode failLabel = ((JumpInsnNode)phoneBranch).label;
                    m.instructions.set(branch, new JumpInsnNode(Opcodes.IFEQ, failLabel));
                    AbstractInsnNode[] remove = new AbstractInsnNode[] {
                        speechField, speechLoad, speechInvoke, speechBranch,
                        phoneField, phoneLoad, phoneInvoke, phoneBranch
                    };
                    for (AbstractInsnNode r : remove) m.instructions.remove(r);
                    reverted++;
                }
            }
        }
        TransportDevicePatch.require(reverted == 1 && initReverted == 1 && deinitReverted == 1,
            "Reverse-check failed on AudioManager: create=" + reverted
                + " init=" + initReverted + " deinit=" + deinitReverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside AudioManager hooks");
    }

    static void verifyAudioManager3Preserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = 0;
        for (MethodNode m : changed.methods) {
            if (!m.name.equals("addingService")
                    || !m.desc.equals("(Lorg/osgi/framework/ServiceReference;)Ljava/lang/Object;")) {
                continue;
            }
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() != Opcodes.ARETURN) continue;
                AbstractInsnNode inv = n.getPrevious();
                while (inv != null && inv.getOpcode() < 0) inv = inv.getPrevious();
                AbstractInsnNode getf = inv != null ? inv.getPrevious() : null;
                while (getf != null && getf.getOpcode() < 0) getf = getf.getPrevious();
                AbstractInsnNode aload = getf != null ? getf.getPrevious() : null;
                while (aload != null && aload.getOpcode() < 0) aload = aload.getPrevious();
                AbstractInsnNode dup = aload != null ? aload.getPrevious() : null;
                while (dup != null && dup.getOpcode() < 0) dup = dup.getPrevious();
                if (dup != null && dup.getOpcode() == Opcodes.DUP
                        && aload instanceof VarInsnNode && aload.getOpcode() == Opcodes.ALOAD
                        && getf instanceof FieldInsnNode && ((FieldInsnNode)getf).name.equals("this$0")
                        && inv instanceof MethodInsnNode && ((MethodInsnNode)inv).owner.equals(FOCUS_POLICY)
                        && ((MethodInsnNode)inv).name.equals("onAudioFocusManagerBound")) {
                    m.instructions.remove(dup);
                    m.instructions.remove(aload);
                    m.instructions.remove(getf);
                    m.instructions.remove(inv);
                    reverted++;
                }
            }
        }
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on AudioManager$3: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift in AudioManager$3");
    }

    static void verifyAudioFocusClient1Preserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = 0;
        for (MethodNode m : changed.methods) {
            if (!m.name.equals("run") || !m.desc.equals("()V")) {
                continue;
            }
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (n.getOpcode() != Opcodes.RETURN) continue;
                AbstractInsnNode invPolicy = prevOpcode(n);
                AbstractInsnNode invMgr = prevOpcode(invPolicy);
                AbstractInsnNode getThis1 = prevOpcode(invMgr);
                AbstractInsnNode aload2 = prevOpcode(getThis1);
                AbstractInsnNode iload1 = prevOpcode(aload2);
                AbstractInsnNode getApp = prevOpcode(iload1);
                AbstractInsnNode aload1 = prevOpcode(getApp);
                if (invPolicy instanceof MethodInsnNode
                        && ((MethodInsnNode)invPolicy).owner.equals(FOCUS_POLICY)
                        && ((MethodInsnNode)invPolicy).name.equals("onAudioFocusChanged")
                        && invMgr instanceof MethodInsnNode
                        && ((MethodInsnNode)invMgr).name.equals("access$2200")
                        && getThis1 instanceof FieldInsnNode
                        && ((FieldInsnNode)getThis1).name.equals("this$1")
                        && aload2 instanceof VarInsnNode && aload2.getOpcode() == Opcodes.ALOAD
                        && iload1 instanceof VarInsnNode && iload1.getOpcode() == Opcodes.ILOAD
                        && getApp instanceof FieldInsnNode
                        && ((FieldInsnNode)getApp).name.equals("val$pAppId")
                        && aload1 instanceof VarInsnNode && aload1.getOpcode() == Opcodes.ALOAD) {
                    m.instructions.remove(aload1);
                    m.instructions.remove(getApp);
                    m.instructions.remove(iload1);
                    m.instructions.remove(aload2);
                    m.instructions.remove(getThis1);
                    m.instructions.remove(invMgr);
                    m.instructions.remove(invPolicy);
                    reverted++;
                }
            }
        }
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on AudioManager$AudioFocusClient$1: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift in AudioManager$AudioFocusClient$1");
    }

    private static AbstractInsnNode prevOpcode(AbstractInsnNode n) {
        AbstractInsnNode cur = n != null ? n.getPrevious() : null;
        while (cur != null && cur.getOpcode() < 0) cur = cur.getPrevious();
        return cur;
    }

    static void verifyStateHandler4Preserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = swapPhoneOrderInExecute(changed, "PHONE", "PHONE_INPUT");
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on StateHandlerImpl$4: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(0), wChanged = new ClassWriter(0);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside StateHandlerImpl$4.execute");
    }

    public static void main(String[] args) throws Exception {
        TransportDevicePatch.require(args.length == 2,
            "usage: AudioLatencyPatch stock.jar output-classes");
        byte[] audioMgrInput, am3Input, afc1Input, sh4Input;
        try (JarFile jar = new JarFile(args[0])) {
            audioMgrInput = TransportDevicePatch.read(jar, AUDIO_MANAGER);
            am3Input = TransportDevicePatch.read(jar, AUDIO_MANAGER_3);
            afc1Input = TransportDevicePatch.read(jar, AUDIO_FOCUS_CLIENT_1);
            sh4Input = TransportDevicePatch.read(jar, STATE_HANDLER_4);
        }
        Path mgrTarget = Paths.get(args[1], AUDIO_MANAGER + ".class");
        Files.createDirectories(mgrTarget.getParent());
        Files.write(mgrTarget, patch(audioMgrInput));

        Path am3Target = Paths.get(args[1], AUDIO_MANAGER_3 + ".class");
        Files.createDirectories(am3Target.getParent());
        Files.write(am3Target, patchAudioManager3(am3Input));

        Path afc1Target = Paths.get(args[1], AUDIO_FOCUS_CLIENT_1 + ".class");
        Files.createDirectories(afc1Target.getParent());
        Files.write(afc1Target, patchAudioFocusClient1(afc1Input));

        Path sh4Target = Paths.get(args[1], STATE_HANDLER_4 + ".class");
        Files.createDirectories(sh4Target.getParent());
        Files.write(sh4Target, patchStateHandler4(sh4Input));
    }
}

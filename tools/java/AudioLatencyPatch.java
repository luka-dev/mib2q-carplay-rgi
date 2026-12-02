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

    static boolean hashKnown(String hash) {
        return hash.equals("724438c2b727452f3d422c48ffc76866f2e7b639ca26538283fe5c4780a9549c") // US/EU/CN MU1003
            || hash.equals("ccef46ed72d8493e5f088e3ea5232799c6b79ae2b32cec4c6a0facee3fcc56cd"); // CN MU1404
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
        for (MethodNode m : c.methods) {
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
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyPreserved(input, result);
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
        for (MethodNode m : changed.methods) {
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
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on AudioManager: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(0), wChanged = new ClassWriter(0);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside AudioManager.createAudioConnectionRequest");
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
        byte[] audioMgrInput, sh4Input;
        try (JarFile jar = new JarFile(args[0])) {
            audioMgrInput = TransportDevicePatch.read(jar, AUDIO_MANAGER);
            sh4Input = TransportDevicePatch.read(jar, STATE_HANDLER_4);
        }
        Path mgrTarget = Paths.get(args[1], AUDIO_MANAGER + ".class");
        Files.createDirectories(mgrTarget.getParent());
        Files.write(mgrTarget, patch(audioMgrInput));

        Path sh4Target = Paths.get(args[1], STATE_HANDLER_4 + ".class");
        Files.createDirectories(sh4Target.getParent());
        Files.write(sh4Target, patchStateHandler4(sh4Input));
    }
}

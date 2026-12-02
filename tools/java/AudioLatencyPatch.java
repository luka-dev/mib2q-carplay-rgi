import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Route CarPlay TMAudioConnection.SPEECH output requests through
 * RequestAudioConnectionWithoutSync (matching stock ANNOUNCEMENT), so
 * StateHandlerImpl$6 starts SPEECH (152) and SPEECH_INPUT (153) concurrently
 * instead of blocking ~350-450ms on 152's fade/route ACK before even
 * requesting mic route 26->23. Android Auto and all other stock paths remain
 * unchanged. */
public final class AudioLatencyPatch {
    private static final String AUDIO_MANAGER = "de/audi/app/terminalmode/audio/AudioManager";
    private static final String TM_CONN = "de/audi/app/terminalmode/audio/TMAudioConnection";
    private static final String TM_CONN_DESC = "L" + TM_CONN + ";";
    private static final String REQ_NO_SYNC =
        "de/audi/app/terminalmode/statemachine/commands/RequestAudioConnectionWithoutSync";
    private static final String CREATE_DESC =
        "(" + TM_CONN_DESC + "Z)Lde/audi/tghu/command/Command;";

    private static AbstractInsnNode nextOpcode(AbstractInsnNode n) {
        AbstractInsnNode cur = n != null ? n.getNext() : null;
        while (cur != null && cur.getOpcode() < 0) cur = cur.getNext();
        return cur;
    }

    static boolean hashKnown(String hash) {
        return hash.equals("724438c2b727452f3d422c48ffc76866f2e7b639ca26538283fe5c4780a9549c") // US/EU/CN MU1003
            || hash.equals("ccef46ed72d8493e5f088e3ea5232799c6b79ae2b32cec4c6a0facee3fcc56cd"); // CN MU1404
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
                insert.add(new FieldInsnNode(Opcodes.GETSTATIC, TM_CONN, "SPEECH", TM_CONN_DESC));
                insert.add(new VarInsnNode(Opcodes.ALOAD, 1));
                insert.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, TM_CONN, "is",
                    "(Ljava/lang/Object;)Z", false));
                insert.add(new JumpInsnNode(Opcodes.IFEQ, failLabel));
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
                if (branch instanceof JumpInsnNode && branch.getOpcode() == Opcodes.IFNE
                        && speechField instanceof FieldInsnNode
                        && ((FieldInsnNode)speechField).name.equals("SPEECH")
                        && speechBranch instanceof JumpInsnNode
                        && speechBranch.getOpcode() == Opcodes.IFEQ) {
                    LabelNode failLabel = ((JumpInsnNode)speechBranch).label;
                    m.instructions.set(branch, new JumpInsnNode(Opcodes.IFEQ, failLabel));
                    m.instructions.remove(speechField);
                    m.instructions.remove(speechLoad);
                    m.instructions.remove(speechInvoke);
                    m.instructions.remove(speechBranch);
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

    public static void main(String[] args) throws Exception {
        TransportDevicePatch.require(args.length == 2,
            "usage: AudioLatencyPatch stock.jar output-classes");
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) {
            input = TransportDevicePatch.read(jar, AUDIO_MANAGER);
        }
        byte[] patched = patch(input);
        Path target = Paths.get(args[1], AUDIO_MANAGER + ".class");
        Files.createDirectories(target.getParent());
        Files.write(target, patched);
    }
}

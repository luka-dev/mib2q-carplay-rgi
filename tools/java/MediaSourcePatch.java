import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Lets MediaSourceCarPlay see the two entry points of the stock media source popup first; the
 *  stock bodies stay as they are and run whenever a hook returns false. */
public final class MediaSourcePatch {
    private static final String TOGGLE = "de/audi/app/media/evo/source/ToggleSourceHandler";
    private static final String ACTIVATION = "de/audi/app/media/evo/source/SourceHMIHandler";
    private static final String LASTMODE = "de/audi/atip/startup/LastmodeHandler";
    private static final String SLOT = "de/audi/app/media/source/ISourceSlot";
    private static final String HOOKS = "com/luka/carplay/input/MediaSourceCarPlay";

    public static void main(String[] args) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) { input = TransportDevicePatch.read(jar, TOGGLE); }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            /* US MU1316 / EU MU1329 / CN MU1003; CN MU1301 / MU1404 differ in padding only */
            hash.equals("df66b1be12b720a5e0fc57c90740633e880608356cc8db277c0eb423fac6d1b5"),
            "Unrecognized ToggleSourceHandler sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            InsnList hook = new InsnList();
            hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
            hook.add(new VarInsnNode(Opcodes.ILOAD, 1));
            if (m.name.equals("actionProxyCallPerformed") && m.desc.equals("(ILjava/util/Map;)V")) {
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, TOGGLE, "currentFocusedSlot", "L" + SLOT + ";"));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "onAction",
                    "(L" + TOGGLE + ";ILjava/lang/Object;)Z", false));
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (n.getOpcode() != Opcodes.RETURN) continue;
                    InsnList after = new InsnList();
                    after.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    after.add(new VarInsnNode(Opcodes.ILOAD, 1));
                    after.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    after.add(new FieldInsnNode(Opcodes.GETFIELD, TOGGLE, "currentFocusedSlot", "L" + SLOT + ";"));
                    after.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "afterAction",
                        "(L" + TOGGLE + ";ILjava/lang/Object;)V", false));
                    m.instructions.insertBefore(n, after);
                }
            } else if (m.name.equals("keyTyped") && m.desc.equals("(III)V")) {
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "onChosen",
                    "(L" + TOGGLE + ";I)Z", false));
            } else {
                continue;
            }
            LabelNode stock = new LabelNode();
            hook.add(new JumpInsnNode(Opcodes.IFEQ, stock));
            hook.add(new InsnNode(Opcodes.RETURN));
            hook.add(stock);
            m.instructions.insertBefore(m.instructions.getFirst(), hook);
            edits++;
        }
        TransportDevicePatch.require(edits == 2, "Expected 2 ToggleSourceHandler edits, got " + edits);
        write(c, TOGGLE, args[1]);
        patchActivation(args[0], args[1]);
        patchLastmode(args[0], args[1]);
    }

    /** The framework gives the audio to a new last used application; not while a source is chosen.
     *  And what it stores as the last source goes through CarPlayLastSource. */
    private static void patchLastmode(String stockJar, String outputDir) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(stockJar)) { input = TransportDevicePatch.read(jar, LASTMODE); }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            /* US MU1316 / EU MU1329 / CN MU1003, then CN MU1301 / MU1404 */
            hash.equals("b68f9737ebf7634d1d3f1fa1f65d945a2ab857c58ae74da6d4bf9b2fd8b02112")
            || hash.equals("e1dbdd10241d576e5320ecd0de4d9b8755aee4411dc178c21a23bbb2bc9dab67"),
            "Unrecognized LastmodeHandler sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        int stores = 0;
        for (MethodNode m : c.methods) {
            if (m.name.equals("writePersistentLastMode") && m.desc.equals("()V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    String getter = ((MethodInsnNode)n).name;
                    boolean app = getter.equals("getLastMode");
                    if (!app && !getter.equals("getLastModeAudio")) continue;
                    m.instructions.insert(n, new MethodInsnNode(Opcodes.INVOKESTATIC,
                        "com/luka/carplay/core/CarPlayLastSource", app ? "app" : "audio", "(I)I", false));
                    stores++;
                }
            }
            if (!m.name.equals("setAudioFocusApp") || !m.desc.equals("(IIZ)V")) continue;
            LabelNode stock = new LabelNode();
            InsnList hook = new InsnList();
            for (int i = 1; i <= 3; i++) hook.add(new VarInsnNode(Opcodes.ILOAD, i));
            hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, "com/luka/carplay/input/SourceSelectionAudio",
                "keep", "(IIZ)Z", false));
            hook.add(new JumpInsnNode(Opcodes.IFEQ, stock));
            hook.add(new InsnNode(Opcodes.RETURN));
            hook.add(stock);
            m.instructions.insertBefore(m.instructions.getFirst(), hook);
            edits++;
        }
        TransportDevicePatch.require(edits == 1, "Expected 1 LastmodeHandler edit, got " + edits);
        TransportDevicePatch.require(stores == 2, "Expected 2 last mode values, got " + stores);
        write(c, LASTMODE, outputDir);
    }

    /** Media requests the audio focus when it comes to the screen; the hook can say it is not needed. */
    private static void patchActivation(String stockJar, String outputDir) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(stockJar)) { input = TransportDevicePatch.read(jar, ACTIVATION); }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            /* US MU1316 / EU MU1329 / CN MU1003, then CN MU1301 / MU1404 */
            hash.equals("adaf820937a4590d409923b95ea51c967f1a57614cda21595188a0f025644022")
            || hash.equals("dd6a35a526a667f8df9b28adc9521c1c1fd8eeab467fb960e931946f8b8c0583"),
            "Unrecognized SourceHMIHandler sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode) || !((MethodInsnNode)n).name.equals("hasFrontAudioFocus")) continue;
                InsnList hook = new InsnList();
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, "frontAudio",
                    "(ZL" + ACTIVATION + ";)Z", false));
                m.instructions.insert(n, hook);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1, "Expected 1 SourceHMIHandler edit, got " + edits);
        write(c, ACTIVATION, outputDir);
    }

    private static void write(ClassNode c, String name, String outputDir) throws Exception {
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(outputDir, name + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}

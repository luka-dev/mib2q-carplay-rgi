import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Tells VolumeAfterMute about volume reports, the mute and the driver's turns in stock
 *  OnOffVolumeRange. Every hook is a call at the start of a method; the stock code stays as it is. */
public final class VolumeAfterMutePatch {
    private static final String RANGE = "de/audi/audio/volume/OnOffVolumeRange";
    private static final String HOOKS = "com/luka/carplay/tone/VolumeAfterMute";
    private static final String SOUND = "Lorg/dsi/ifc/audio/DSISound;";

    private static InsnList hook(MethodNode m) {
        InsnList l = new InsnList();
        String name = null, desc = "()V";
        if (m.name.equals("setVolume") && m.desc.equals("(III)V")) {
            name = "onVolume";
            desc = "(III)V";
        } else if (m.name.equals("updateConnStatus") && m.desc.equals("(III)V")) {
            name = "onStatus";
            desc = "(" + SOUND + "III)V";
            l.add(new VarInsnNode(Opcodes.ALOAD, 0));
            l.add(new FieldInsnNode(Opcodes.GETFIELD, RANGE, "dsiSound", SOUND));
        } else if (m.name.equals("mute") && m.desc.equals("()V")) {
            name = "onMute";
        } else if ((m.name.equals("increaseVolume") || m.name.equals("decreaseVolume"))
                && m.desc.equals("(II)V")) {
            name = "onTurned";
        }
        if (name == null) return null;
        if (desc.endsWith("III)V")) {
            for (int i = 1; i <= 3; i++) l.add(new VarInsnNode(Opcodes.ILOAD, i));
        }
        l.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HOOKS, name, desc, false));
        return l;
    }

    public static void main(String[] args) throws Exception {
        byte[] input;
        try (JarFile jar = new JarFile(args[0])) { input = TransportDevicePatch.read(jar, RANGE); }
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            /* US MU1316 / EU MU1329 / CN MU1003 */
            hash.equals("e5b949453cc0fcbcb765435103298e9b9cc4aa99bbb681bd7c3d79735823615a")
            /* CN MU1301 / MU1404 */
            || hash.equals("264fa89ed65ca76c964ffd6903b4e0b0abec42858616c1f833c231a6f90b9a2e"),
            "Unrecognized OnOffVolumeRange sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            InsnList hook = hook(m);
            if (hook == null) continue;
            m.instructions.insert(hook);
            edits++;
        }
        TransportDevicePatch.require(edits == 5, "Expected 5 OnOffVolumeRange edits, got " + edits);

        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(args[1], RANGE + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}

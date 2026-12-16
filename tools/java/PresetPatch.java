import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Keep stock Preset / PresetManager / PresetController bodies intact while:
 *   1. Capturing PresetManager at construction (CarPlayPresetHandler.registerPresetManager)
 *   2. Mapping Preset.getIconType() for CarPlay executionType=8 to valid stock pill icons (2..6)
 *   3. Binding cached app PNG icons via IconController in PresetController.configureLayoutStored/New. */
public final class PresetPatch {
    private static final String PRESET = "de/audi/atip/preset/Preset";
    private static final String PRESET_MGR = "de/eso/widgets/preset/PresetManager";
    private static final String PRESET_MGR_NAR = "de/eso/widgets/preset/PresetManagerNAR";
    private static final String PRESET_MGR_NAR_RUN = "de/eso/widgets/preset/PresetManagerNAR$1";
    private static final String PRESET_CTRL = "de/eso/widgets/preset/PresetController";
    private static final String HANDLER = "com/luka/carplay/applinks/CarPlayPresetHandler";
    private static final String ICON_CTRL = "de/esolutions/hmi/widgets/audi/evo/widgets/IconController";

    public static void main(String[] args) throws Exception {
        try (JarFile jar = new JarFile(args[0])) {
            patchPreset(jar, args[1]);
            patchPresetManager(jar, args[1]);
            patchPresetManagerNAR(jar, args[1]);
            patchPresetManagerNARRunnable(jar, args[1]);
            patchPresetController(jar, args[1]);
        }
    }

    private static void patchPreset(JarFile jar, String outDir) throws Exception {
        byte[] input = TransportDevicePatch.read(jar, PRESET);
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            hash.equals("4257547c119b8f23b02753b2ec09479fe1e42cc24523e351c3f8b5244105ed19") // US MU1316 / EU MU1329
            || hash.equals("ea33699b1d3abd3b5df024e3965aebadf2f5426a5099bcefb05289ba505bf015") // CN MU1003
            || hash.equals("378dafc45a948642190c77f5505abdfe65f0f33a0c8fd75cd4275b268d10bfb6"), // CN MU1404
            "Unrecognized Preset sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("getIconType") || !m.desc.equals("()I")) continue;
            InsnList hook = new InsnList();
            LabelNode cont = new LabelNode();
            hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
            hook.add(new FieldInsnNode(Opcodes.GETFIELD, PRESET, "executionType", "I"));
            hook.add(new IntInsnNode(Opcodes.BIPUSH, 8));
            hook.add(new JumpInsnNode(Opcodes.IF_ICMPNE, cont));
            hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
            hook.add(new FieldInsnNode(Opcodes.GETFIELD, PRESET, "data", "Ljava/io/Serializable;"));
            hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                "headlineIconType", "(Ljava/io/Serializable;)I", false));
            hook.add(new InsnNode(Opcodes.IRETURN));
            hook.add(cont);
            m.instructions.insertBefore(m.instructions.getFirst(), hook);
            edits++;
        }
        TransportDevicePatch.require(edits == 1, "Expected Preset.getIconType()I once, got " + edits);
        writeClass(outDir, PRESET, c);
    }

    private static void patchPresetManager(JarFile jar, String outDir) throws Exception {
        byte[] input = TransportDevicePatch.read(jar, PRESET_MGR);
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            hash.equals("a748bc6ab71b6b79b0a492d9c4ec96864538e31e1c14008d798c6832e6e06bc8") // US / EU / CN MU1003
            || hash.equals("0eec9800f90ea233529dfb15feb939e573fc7b1b3eb0f8134d966d28f9406b1d"), // CN MU1404
            "Unrecognized PresetManager sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int initEdits = 0;
        int saveEdits = 0;
        int execEdits = 0;
        int defLookupEdits = 0;
        for (MethodNode m : c.methods) {
            if (m.name.equals("<init>")) {
                for (AbstractInsnNode insn = m.instructions.getFirst(); insn != null; insn = insn.getNext()) {
                    if (insn.getOpcode() == Opcodes.RETURN) {
                        InsnList hook = new InsnList();
                        hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                        hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                            "registerPresetManager", "(Ljava/lang/Object;)V", false));
                        m.instructions.insertBefore(insn, hook);
                        initEdits++;
                    }
                }
            } else if (m.name.equals("saveToPersistence") && m.desc.equals("(I)V")) {
                for (AbstractInsnNode insn = m.instructions.getFirst(); insn != null; insn = insn.getNext()) {
                    if (insn.getOpcode() == Opcodes.RETURN) {
                        InsnList hook = new InsnList();
                        hook.add(new VarInsnNode(Opcodes.ILOAD, 1));
                        hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                            "onPresetPersisted", "(I)V", false));
                        m.instructions.insertBefore(insn, hook);
                        saveEdits++;
                    }
                }
            } else if (m.name.equals("handleExecution") && m.desc.equals("(I)Z")) {
                for (AbstractInsnNode insn = m.instructions.getFirst(); insn != null; insn = insn.getNext()) {
                    if (insn.getOpcode() == Opcodes.INVOKEVIRTUAL && insn instanceof MethodInsnNode) {
                        MethodInsnNode call = (MethodInsnNode) insn;
                        if (call.owner.equals("de/eso/widgets/preset/PresetExecutionHandlerRegistry")
                                && call.name.equals("getPresetExecutionHandler")
                                && call.desc.equals("(I)Lde/audi/atip/preset/IAppPresetExecutionHandler;")) {
                            InsnList hook = new InsnList();
                            hook.add(new VarInsnNode(Opcodes.ILOAD, 4));
                            hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                                "resolveExecutionHandler",
                                "(Lde/audi/atip/preset/IAppPresetExecutionHandler;I)Lde/audi/atip/preset/IAppPresetExecutionHandler;",
                                false));
                            m.instructions.insert(insn, hook);
                            execEdits++;
                            break;
                        }
                    }
                }
            } else if (m.name.equals("sendDefinitionRequest") && m.desc.equals("(I)V")) {
                for (AbstractInsnNode insn = m.instructions.getFirst(); insn != null; insn = insn.getNext()) {
                    if (insn.getOpcode() == Opcodes.INVOKEVIRTUAL && insn instanceof MethodInsnNode) {
                        MethodInsnNode call = (MethodInsnNode) insn;
                        if (call.owner.equals("de/eso/widgets/preset/PresetDefinitionHandlerRegistry")
                                && call.name.equals("getPresetDefinitionHandler")
                                && call.desc.equals("(II)Lde/audi/atip/preset/IAppPresetDefinitionHandler;")) {
                            /* First lookup in sendDefinitionRequest is TYPE_LIST where local 4 is modelId. */
                            InsnList hook = new InsnList();
                            hook.add(new VarInsnNode(Opcodes.ILOAD, 4));
                            hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                                "resolveDefinitionHandler",
                                "(Lde/audi/atip/preset/IAppPresetDefinitionHandler;I)Lde/audi/atip/preset/IAppPresetDefinitionHandler;",
                                false));
                            m.instructions.insert(insn, hook);
                            defLookupEdits++;
                            break;
                        }
                    }
                }
            }
        }
        TransportDevicePatch.require(initEdits >= 1, "Expected PresetManager.<init> return, got " + initEdits);
        TransportDevicePatch.require(saveEdits == 1, "Expected PresetManager.saveToPersistence(I)V return once, got " + saveEdits);
        TransportDevicePatch.require(execEdits == 1, "Expected PresetManager.handleExecution lookup once, got " + execEdits);
        TransportDevicePatch.require(defLookupEdits == 1, "Expected PresetManager.sendDefinitionRequest TYPE_LIST lookup once, got " + defLookupEdits);
        writeClass(outDir, PRESET_MGR, c);
    }

    /** NAR units instantiate PresetManagerNAR, which rejects executionType != 1 in
     *  responseDefineEvent ("Not storable") and forwards saveToPersistence to
     *  ITunerNARHandler (overwriting radio presets). Allow executionType == 8 and
     *  skip ITunerNARHandler for CarPlay presets. */
    private static void patchPresetManagerNAR(JarFile jar, String outDir) throws Exception {
        byte[] input = TransportDevicePatch.read(jar, PRESET_MGR_NAR);
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            hash.equals("43a60ba73b18b991f54763857ebe2f47cb33c88fde959f4a2a63d2739d8dae06") // US MU1316 / EU MU1329 / CN MU1003
            || hash.equals("346f6470cc772c530b7560aefc4f014216b29804fd8c95e3612c3589c91eaf68"), // CN MU1404
            "Unrecognized PresetManagerNAR sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int defEdits = 0;
        int saveEdits = 0;
        String defDesc = "(Lde/audi/atip/preset/DefinitionRequest;ILjava/io/Serializable;"
            + "Lde/audi/atip/hmi/model/PresetListRow;I)V";
        for (MethodNode m : c.methods) {
            if (m.name.equals("responseDefineEvent") && m.desc.equals(defDesc)) {
                InsnList hook = new InsnList();
                LabelNode cont = new LabelNode();
                hook.add(new VarInsnNode(Opcodes.ILOAD, 5));
                hook.add(new IntInsnNode(Opcodes.BIPUSH, 8));
                hook.add(new JumpInsnNode(Opcodes.IF_ICMPNE, cont));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 1));
                hook.add(new VarInsnNode(Opcodes.ILOAD, 2));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 3));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 4));
                hook.add(new VarInsnNode(Opcodes.ILOAD, 5));
                hook.add(new MethodInsnNode(Opcodes.INVOKESPECIAL, PRESET_MGR,
                    "responseDefineEvent", defDesc, false));
                hook.add(new InsnNode(Opcodes.RETURN));
                hook.add(cont);
                m.instructions.insertBefore(m.instructions.getFirst(), hook);
                defEdits++;
            } else if (m.name.equals("saveToPersistence") && m.desc.equals("(I)V")) {
                for (AbstractInsnNode insn = m.instructions.getFirst(); insn != null; insn = insn.getNext()) {
                    if (insn.getOpcode() == Opcodes.ASTORE && insn instanceof VarInsnNode
                            && ((VarInsnNode) insn).var == 3) {
                        InsnList hook = new InsnList();
                        LabelNode cont = new LabelNode();
                        hook.add(new VarInsnNode(Opcodes.ALOAD, 3));
                        hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                            "isCarPlayPreset", "(Lde/audi/atip/preset/Preset;)Z", false));
                        hook.add(new JumpInsnNode(Opcodes.IFEQ, cont));
                        hook.add(new InsnNode(Opcodes.RETURN));
                        hook.add(cont);
                        m.instructions.insert(insn, hook);
                        saveEdits++;
                        break;
                    }
                }
            }
        }
        TransportDevicePatch.require(defEdits == 1, "Expected PresetManagerNAR.responseDefineEvent once, got " + defEdits);
        TransportDevicePatch.require(saveEdits == 1, "Expected PresetManagerNAR.saveToPersistence once, got " + saveEdits);
        writeClass(outDir, PRESET_MGR_NAR, c);
    }

    /** Guard PresetManagerNAR$1.run() on the HMI event-dispatcher thread (where PresetStorage
     *  is serialized with saveToPersistence/clearSlot) so NAR Radio MemoryListHandler /
     *  SdarsDsiUpListener callbacks cannot overwrite a CarPlay preset slot. */
    private static void patchPresetManagerNARRunnable(JarFile jar, String outDir) throws Exception {
        byte[] input = TransportDevicePatch.read(jar, PRESET_MGR_NAR_RUN);
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            hash.equals("8fd42d0a151688d02e633a83aa639e5dc59243c6c954e404286fe8866aa786d7") // US MU1316 / EU MU1329 / CN MU1003
            || hash.equals("6af698e271f9adef8fea7f1dd65178fc61339e76c8dff0e9af731df98131aeac"), // CN MU1404
            "Unrecognized PresetManagerNAR$1 sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int runEdits = 0;
        for (MethodNode m : c.methods) {
            if (m.name.equals("run") && m.desc.equals("()V")) {
                InsnList hook = new InsnList();
                LabelNode cont = new LabelNode();
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, PRESET_MGR_NAR_RUN,
                    "this$0", "Lde/eso/widgets/preset/PresetManagerNAR;"));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, PRESET_MGR_NAR_RUN,
                    "val$request", "Lde/audi/atip/preset/DefinitionRequest;"));
                hook.add(new VarInsnNode(Opcodes.ALOAD, 0));
                hook.add(new FieldInsnNode(Opcodes.GETFIELD, PRESET_MGR_NAR_RUN,
                    "val$executionType", "I"));
                hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                    "shouldBlockExternalPresetOverwrite",
                    "(Ljava/lang/Object;Lde/audi/atip/preset/DefinitionRequest;I)Z", false));
                hook.add(new JumpInsnNode(Opcodes.IFEQ, cont));
                hook.add(new InsnNode(Opcodes.RETURN));
                hook.add(cont);
                m.instructions.insertBefore(m.instructions.getFirst(), hook);
                runEdits++;
            }
        }
        TransportDevicePatch.require(runEdits == 1, "Expected PresetManagerNAR$1.run once, got " + runEdits);
        writeClass(outDir, PRESET_MGR_NAR_RUN, c);
    }

    private static void patchPresetController(JarFile jar, String outDir) throws Exception {
        byte[] input = TransportDevicePatch.read(jar, PRESET_CTRL);
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(
            hash.equals("b0daa428481b14ef62c6e423a05141b712240175eacb1c8777a8c4a34c581bfb") // US / EU
            || hash.equals("682a2801044bdf680fd0c7c0b9feb84283096428df50edec99cff2cd689b34d1") // CN MU1003
            || hash.equals("23a34fed1bff0e5efaa49be9e1c035f8d3c7c5ba4b996bf341940b91088a7528"), // CN MU1404
            "Unrecognized PresetController sha256=" + hash);

        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        c.version = Opcodes.V1_4;
        int edits = 0;
        for (MethodNode m : c.methods) {
            int modelId = 0;
            if (m.name.equals("configureLayoutStored")) modelId = 4128;
            else if (m.name.equals("configureLayoutNew")) modelId = 4127;
            else continue;

            boolean patched = false;
            for (AbstractInsnNode insn = m.instructions.getFirst(); insn != null; insn = insn.getNext()) {
                if (insn.getOpcode() == Opcodes.INVOKEVIRTUAL && insn instanceof MethodInsnNode) {
                    MethodInsnNode call = (MethodInsnNode) insn;
                    if (call.owner.equals(ICON_CTRL) && call.name.equals("updateContent") && call.desc.equals("()V")) {
                        InsnList hook = new InsnList();
                        hook.add(new InsnNode(Opcodes.DUP));
                        hook.add(new FieldInsnNode(Opcodes.GETSTATIC, PRESET_CTRL,
                            "hmiService", "Lde/audi/tghu/hmi/evo/IHMIServiceEvo;"));
                        hook.add(new InsnNode(Opcodes.SWAP));
                        hook.add(new VarInsnNode(Opcodes.ALOAD, 2));
                        hook.add(new IntInsnNode(Opcodes.SIPUSH, modelId));
                        hook.add(new MethodInsnNode(Opcodes.INVOKESTATIC, HANDLER,
                            "bindPreviewIcon",
                            "(Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;I)V",
                            false));
                        m.instructions.insertBefore(call, hook);
                        patched = true;
                        edits++;
                        break; /* Only the primary main icon (list.get(1)), leave sub-icon alone */
                    }
                }
            }
            TransportDevicePatch.require(patched, "Did not find IconController.updateContent in " + m.name);
        }
        TransportDevicePatch.require(edits == 2, "Expected 2 PresetController edits, got " + edits);
        writeClass(outDir, PRESET_CTRL, c);
    }

    private static void writeClass(String outDir, String internalName, ClassNode c) throws Exception {
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        Path path = Paths.get(outDir, internalName + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, out.toByteArray());
    }
}

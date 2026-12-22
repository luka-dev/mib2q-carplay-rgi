import java.nio.file.*;
import java.util.jar.JarFile;
import org.objectweb.asm.*;
import org.objectweb.asm.tree.*;

/** Static bytecode patches for stock Audi SDS/BAP virtual-cockpit and center-MMI
 *  status-overlay handling:
 *  1. SDSHMIListener.handleIgnoreDialogStartTrigger(IZ)V:
 *     Suppress checkCombiState() (stale VC popup 9/12/13 + 3 s tempCombiTimer)
 *     when CarPlay is actively handling a steering-wheel PTT press (pttIgnore=true,
 *     pttBlocked != 5, CarPlay terminal-mode active).
 *  2. SDSHMIListener.resetTempCombiState(Z)V:
 *     Keep timer cancellation and internal tempCombiState cleanup, but skip
 *     setCombiState(...) while CarPlay Siri owns BAP SDS_State=14 ("External SDS").
 *  3. SDSHMIListener.keyPressed(III)V + indicateSDSStatus(ILjava/lang/String;)V:
 *     Scope-guard checkPTTConditions() during steering-wheel PTT (1400001..1400004)
 *     when CarPlay is active and external SDS is not blocked (pttBlocked != 5) so
 *     indicateSDSStatus() skips ChoiceModel 335 error overlays (5 = SWaP disabled,
 *     6 = APS/OPS, 10 = ADS, 1 = waiting for language) and statusBarTimer while
 *     keeping native MMI screen SDS buttons and stock return codes intact.
 *  4. SDSAdapter.disablePTT(ZZB)V (US_MU1316 / EU_MU1329 only; CN already clean):
 *     Remove the stock early return `if (!disableStatus && !status) return;` before
 *     updateSDSCombiState(!disableStatus, topDisabler), which permanently latched
 *     tempCombiState=12 (APS/OPS/RVC unavailable) after parking assist exited.
 *  5. SDSHMIListener.updateStatusExternalSDS(Z)V (US_MU1316 only; shared US/ER/JP JAR):
 *     Stock EU_MU1329 additionally calls SDSModelAccess.setRecognizer(1) after
 *     setSDSStatus(9) and setRecognizer(0) after setSDSStatus(0). Guard both calls
 *     behind TerminalModeSDSHandler.shouldUpdateExternalRecognizer() (driven by
 *     SDS_EXT_RECOGNIZER=1 on ER units) so US/JP keep stock MU1316 behavior while
 *     EU preserves ChoiceModel 324 updates without shipping a separate 800 KB JAR.
 *  6. VirtualGUIManager.setSDSStatusChoice (US/EU (ZI)V, CN ()V):
 *     Suppress the center-MMI ChoiceModel 335 overlay (5 = "SDS not installed",
 *     1 = "SDS not initialized") and pttTimer restart while CarPlay is active.
 *     Stock US/EU only suppressed long press (keyCode 23) on release, so short-press
 *     Siri (keyCode 18) triggered value 5/1; on US/EU the guard is gated on
 *     isReleased==true so keyPressed(23) preserves stock sdsStatusChoiceLongPress
 *     tracking across a mid-hold disconnect. Stock CN never checked TerminalMode.
 *  7. AbstractKeyEventDistributor.sendMessagesOnKeyPress(I)V:
 *     Suppress fw.getMsgDistrib().sendMessage(58) while CarPlay is active (keeping
 *     fw.getPowerMgr().keyPTTPressed() and keyCode 49 -> sendMessage(59) intact) so
 *     MFLKeyHandler.processMsg(58) (VC "button not functional" on sysConst(460)==0)
 *     and CombiModuleAudio.processMsg(58) (BAP SDS_State=8/2 + 3 s tempSDSStateTimer)
 *     do not fire on CarPlay PTT presses.
 *  8. CombiModuleAudio$1.fireTimer(Timer)V:
 *     Skip restoring tempSDSStateOldState over BAP when CarPlay Siri owns
 *     BAP SDS_State=14 (covers a tempSDSStateTimer armed right before CarPlay started). */
public final class SDSCombiPatch {
    private static final String SDS_HMI = "de/audi/app/sdsmanager/SDSHMIListener";
    private static final String SDS_ADAPTER = "de/audi/app/sdsmanager/apps/SDSAdapter";
    private static final String SDS_MODEL_ACCESS = "de/audi/app/sdsmanager/SDSModelAccess";
    private static final String APP_SDS_MGR = "de/audi/app/sdsmanager/AppSDSManager";
    private static final String VGUI_MGR = "de/audi/kbd/hmi/VirtualGUIManager";
    private static final String KBD_DIST = "de/audi/kbd/hmi/AbstractKeyEventDistributor";
    private static final String MSG_DISTRIB = "de/audi/atip/msg/MsgDistributor";
    private static final String COMBI_AUDIO_TIMER =
        "de/audi/app/combi/bap/app/audio/CombiModuleAudio$1";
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

    private static final String HASH_VGUI_US_EU =
        "34438881bd340d2d25e5c89b5857081ddc92f2b2fd3874fb7a651714930eb64f";
    private static final String HASH_VGUI_CN_1003 =
        "609e4905f80430a0eb2144600496c326b1e67f01cb256c4af40df6c21ccb4e3f";
    private static final String HASH_VGUI_CN_1404 =
        "73b349acdd0d3044090fc29d83cf5cd7ff5ae6359ceae09bf467a7f6aab116e3";

    private static final String HASH_KBD_DIST_US_EU_CN1003 =
        "d99a12209c2a76d118cac1216838b69b958e6d344666f1c9bd64bb9d5c7ed01b";
    private static final String HASH_KBD_DIST_CN_1404 =
        "78217ee15a18ce24adfc3f35c36e7a07fd016e4920abf1a76ae545b58029239d";

    private static final String HASH_COMBI_AUDIO_TIMER_US_EU_CN1003 =
        "f2a641282db412ff1d8172bcb0237e527677a31b0600a4d7f9d5babe4b662b44";
    private static final String HASH_COMBI_AUDIO_TIMER_CN_1404 =
        "707f6f92cbb8be4c0638844210250f69b492bca9dfd073f63ecaaadcaf9a8a55";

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

    static boolean vguiHashKnown(String hash) {
        return hash.equals(HASH_VGUI_US_EU)
            || hash.equals(HASH_VGUI_CN_1003)
            || hash.equals(HASH_VGUI_CN_1404);
    }

    static boolean kbdDistHashKnown(String hash) {
        return hash.equals(HASH_KBD_DIST_US_EU_CN1003)
            || hash.equals(HASH_KBD_DIST_CN_1404);
    }

    static boolean combiAudioTimerHashKnown(String hash) {
        return hash.equals(HASH_COMBI_AUDIO_TIMER_US_EU_CN1003)
            || hash.equals(HASH_COMBI_AUDIO_TIMER_CN_1404);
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
        int keyPressedEdits = 0;
        int indicateEdits = 0;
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
            } else if (m.name.equals("keyPressed") && m.desc.equals("(III)V")) {
                TransportDevicePatch.require(m.tryCatchBlocks.isEmpty(),
                    "Unexpected pre-existing try/catch blocks in SDSHMIListener.keyPressed");
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESPECIAL
                            || !call.owner.equals(SDS_HMI)
                            || !call.name.equals("checkPTTConditions")
                            || !call.desc.equals("()I")) {
                        continue;
                    }
                    AbstractInsnNode aload0 = prevOpcode(call);
                    TransportDevicePatch.require(aload0 instanceof VarInsnNode
                            && aload0.getOpcode() == Opcodes.ALOAD
                            && ((VarInsnNode)aload0).var == 0,
                        "Expected ALOAD 0 before SDSHMIListener.checkPTTConditions in keyPressed");
                    int tmpSlot = m.maxLocals;
                    LabelNode tryStart = new LabelNode();
                    LabelNode tryEnd = new LabelNode();
                    LabelNode catchStart = new LabelNode();
                    LabelNode after = new LabelNode();

                    InsnList enter = new InsnList();
                    enter.add(new VarInsnNode(Opcodes.ILOAD, 1));
                    enter.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    enter.add(new FieldInsnNode(Opcodes.GETFIELD, SDS_HMI, "sdsManager",
                        "L" + APP_SDS_MGR + ";"));
                    enter.add(new MethodInsnNode(Opcodes.INVOKEVIRTUAL, APP_SDS_MGR,
                        "getPTTBlocked", "()B", false));
                    enter.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    enter.add(new FieldInsnNode(Opcodes.GETFIELD, SDS_HMI, "terminalModeSDSHandler",
                        "L" + TM_SDS_IFACE + ";"));
                    enter.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                        "enterPttStatusSuppress", "(IBL" + TM_SDS_IFACE + ";)Z", false));
                    enter.add(new VarInsnNode(Opcodes.ISTORE, tmpSlot));
                    enter.add(tryStart);
                    m.instructions.insertBefore(aload0, enter);

                    InsnList exit = new InsnList();
                    exit.add(tryEnd);
                    exit.add(new VarInsnNode(Opcodes.ILOAD, tmpSlot));
                    exit.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                        "exitPttStatusSuppress", "(Z)V", false));
                    exit.add(new JumpInsnNode(Opcodes.GOTO, after));
                    exit.add(catchStart);
                    exit.add(new VarInsnNode(Opcodes.ILOAD, tmpSlot));
                    exit.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                        "exitPttStatusSuppress", "(Z)V", false));
                    exit.add(new InsnNode(Opcodes.ATHROW));
                    exit.add(after);
                    m.instructions.insert(call, exit);

                    m.tryCatchBlocks.add(new TryCatchBlockNode(tryStart, tryEnd, catchStart, null));
                    keyPressedEdits++;
                }
            } else if (m.name.equals("indicateSDSStatus") && m.desc.equals("(ILjava/lang/String;)V")) {
                TransportDevicePatch.require(m.tryCatchBlocks.isEmpty(),
                    "Unexpected pre-existing try/catch blocks in SDSHMIListener.indicateSDSStatus");
                LabelNode proceed = new LabelNode();
                InsnList guard = new InsnList();
                guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                    "isPttStatusSuppressed", "()Z", false));
                guard.add(new JumpInsnNode(Opcodes.IFEQ, proceed));
                guard.add(new InsnNode(Opcodes.RETURN));
                guard.add(proceed);
                m.instructions.insert(guard);
                indicateEdits++;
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
        TransportDevicePatch.require(keyPressedEdits == 1,
            "Expected 1 checkPTTConditions() in keyPressed, got " + keyPressedEdits);
        TransportDevicePatch.require(indicateEdits == 1,
            "Expected 1 indicateSDSStatus guard, got " + indicateEdits);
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
        int keyPressedReverted = 0;
        int indicateReverted = 0;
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
            } else if (m.name.equals("keyPressed") && m.desc.equals("(III)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESTATIC
                            || !call.owner.equals(TM_SDS_HANDLER)
                            || !call.name.equals("enterPttStatusSuppress")) {
                        continue;
                    }
                    AbstractInsnNode p6 = prevOpcode(call);
                    AbstractInsnNode p5 = prevOpcode(p6);
                    AbstractInsnNode p4 = prevOpcode(p5);
                    AbstractInsnNode p3 = prevOpcode(p4);
                    AbstractInsnNode p2 = prevOpcode(p3);
                    AbstractInsnNode p1 = prevOpcode(p2);
                    AbstractInsnNode istore = nextOpcode(call);
                    AbstractInsnNode aload0 = nextOpcode(istore);
                    AbstractInsnNode checkCall = nextOpcode(aload0);
                    AbstractInsnNode iload1 = nextOpcode(checkCall);
                    AbstractInsnNode exit1 = nextOpcode(iload1);
                    AbstractInsnNode go = nextOpcode(exit1);
                    AbstractInsnNode iload2 = nextOpcode(go);
                    AbstractInsnNode exit2 = nextOpcode(iload2);
                    AbstractInsnNode athrow = nextOpcode(exit2);
                    TransportDevicePatch.require(p1 instanceof VarInsnNode
                            && p1.getOpcode() == Opcodes.ILOAD && ((VarInsnNode)p1).var == 1
                            && p2 instanceof VarInsnNode
                            && p2.getOpcode() == Opcodes.ALOAD && ((VarInsnNode)p2).var == 0
                            && p3 instanceof FieldInsnNode
                            && p3.getOpcode() == Opcodes.GETFIELD && ((FieldInsnNode)p3).name.equals("sdsManager")
                            && p4 instanceof MethodInsnNode
                            && p4.getOpcode() == Opcodes.INVOKEVIRTUAL && ((MethodInsnNode)p4).name.equals("getPTTBlocked")
                            && p5 instanceof VarInsnNode
                            && p5.getOpcode() == Opcodes.ALOAD && ((VarInsnNode)p5).var == 0
                            && p6 instanceof FieldInsnNode
                            && p6.getOpcode() == Opcodes.GETFIELD
                            && ((FieldInsnNode)p6).name.equals("terminalModeSDSHandler")
                            && istore instanceof VarInsnNode && istore.getOpcode() == Opcodes.ISTORE
                            && aload0 instanceof VarInsnNode && aload0.getOpcode() == Opcodes.ALOAD
                            && ((VarInsnNode)aload0).var == 0
                            && checkCall instanceof MethodInsnNode
                            && ((MethodInsnNode)checkCall).name.equals("checkPTTConditions")
                            && iload1 instanceof VarInsnNode && iload1.getOpcode() == Opcodes.ILOAD
                            && ((VarInsnNode)iload1).var == ((VarInsnNode)istore).var
                            && exit1 instanceof MethodInsnNode
                            && ((MethodInsnNode)exit1).name.equals("exitPttStatusSuppress")
                            && go instanceof JumpInsnNode && go.getOpcode() == Opcodes.GOTO
                            && nextOpcode(((JumpInsnNode)go).label) == nextOpcode(athrow)
                            && iload2 instanceof VarInsnNode && iload2.getOpcode() == Opcodes.ILOAD
                            && ((VarInsnNode)iload2).var == ((VarInsnNode)istore).var
                            && exit2 instanceof MethodInsnNode
                            && ((MethodInsnNode)exit2).name.equals("exitPttStatusSuppress")
                            && athrow != null && athrow.getOpcode() == Opcodes.ATHROW,
                        "Reverse-check failed on keyPressed checkPTTConditions guard");
                    int removedTcb = 0;
                    for (int i = m.tryCatchBlocks.size() - 1; i >= 0; i--) {
                        TryCatchBlockNode tcb = m.tryCatchBlocks.get(i);
                        if (tcb.type == null
                                && nextOpcode(tcb.start) == aload0
                                && prevOpcode(tcb.end) == checkCall
                                && nextOpcode(tcb.handler) == iload2) {
                            m.tryCatchBlocks.remove(i);
                            removedTcb++;
                        }
                    }
                    TransportDevicePatch.require(removedTcb == 1,
                        "Reverse-check failed on keyPressed try/finally block: " + removedTcb);
                    AbstractInsnNode[] remove = new AbstractInsnNode[] {
                        p1, p2, p3, p4, p5, p6, call, istore,
                        iload1, exit1, go, iload2, exit2, athrow
                    };
                    for (AbstractInsnNode r : remove) m.instructions.remove(r);
                    keyPressedReverted++;
                }
            } else if (m.name.equals("indicateSDSStatus") && m.desc.equals("(ILjava/lang/String;)V")) {
                for (AbstractInsnNode n : m.instructions.toArray()) {
                    if (!(n instanceof MethodInsnNode)) continue;
                    MethodInsnNode call = (MethodInsnNode)n;
                    if (call.getOpcode() != Opcodes.INVOKESTATIC
                            || !call.owner.equals(TM_SDS_HANDLER)
                            || !call.name.equals("isPttStatusSuppressed")) {
                        continue;
                    }
                    AbstractInsnNode jump = nextOpcode(call);
                    AbstractInsnNode ret = nextOpcode(jump);
                    TransportDevicePatch.require(jump instanceof JumpInsnNode
                            && jump.getOpcode() == Opcodes.IFEQ
                            && ret != null && ret.getOpcode() == Opcodes.RETURN
                            && nextOpcode(((JumpInsnNode)jump).label) == nextOpcode(ret),
                        "Reverse-check failed on indicateSDSStatus guard");
                    m.instructions.remove(call);
                    m.instructions.remove(jump);
                    m.instructions.remove(ret);
                    indicateReverted++;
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
                && keyPressedReverted == 1 && indicateReverted == 1
                && recogReverted == expectedRecog,
            "Reverse-check failed on SDSHMIListener: ignore=" + ignoreReverted
                + " reset=" + resetReverted + " keyPressed=" + keyPressedReverted
                + " indicate=" + indicateReverted + " recog=" + recogReverted);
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

    static byte[] patchVirtualGuiManager(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(vguiHashKnown(hash),
            "Unrecognized VirtualGUIManager class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(VGUI_MGR), "Wrong VirtualGUIManager class name");
        c.version = Opcodes.V1_4;

        boolean isUsEu = hash.equals(HASH_VGUI_US_EU);
        String expectedDesc = isUsEu ? "(ZI)V" : "()V";
        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("setSDSStatusChoice") || !m.desc.equals(expectedDesc)) continue;
            TransportDevicePatch.require(m.tryCatchBlocks.isEmpty(),
                "Unexpected pre-existing try/catch blocks in VirtualGUIManager.setSDSStatusChoice");
            LabelNode proceed = new LabelNode();
            InsnList guard = new InsnList();
            if (isUsEu) {
                guard.add(new VarInsnNode(Opcodes.ILOAD, 1));
                guard.add(new JumpInsnNode(Opcodes.IFEQ, proceed));
            }
            guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                "shouldSuppressSdsStatusOverlay", "()Z", false));
            guard.add(new JumpInsnNode(Opcodes.IFEQ, proceed));
            if (isUsEu) {
                guard.add(new VarInsnNode(Opcodes.ALOAD, 0));
                guard.add(new InsnNode(Opcodes.ICONST_0));
                guard.add(new FieldInsnNode(Opcodes.PUTFIELD, VGUI_MGR,
                    "sdsStatusChoiceLongPress", "Z"));
            }
            guard.add(new InsnNode(Opcodes.RETURN));
            guard.add(proceed);
            m.instructions.insert(guard);
            edits++;
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 setSDSStatusChoice" + expectedDesc + " in VirtualGUIManager, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyVirtualGuiManagerPreserved(input, result, isUsEu);
        return result;
    }

    static void verifyVirtualGuiManagerPreserved(byte[] input, byte[] output, boolean isUsEu) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        String expectedDesc = isUsEu ? "(ZI)V" : "()V";
        int reverted = 0;
        for (MethodNode m : changed.methods) {
            if (!m.name.equals("setSDSStatusChoice") || !m.desc.equals(expectedDesc)) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.getOpcode() != Opcodes.INVOKESTATIC
                        || !call.owner.equals(TM_SDS_HANDLER)
                        || !call.name.equals("shouldSuppressSdsStatusOverlay")) {
                    continue;
                }
                AbstractInsnNode jump = nextOpcode(call);
                TransportDevicePatch.require(jump instanceof JumpInsnNode
                        && jump.getOpcode() == Opcodes.IFEQ,
                    "Reverse-check failed on VirtualGUIManager.setSDSStatusChoice jump");
                if (isUsEu) {
                    AbstractInsnNode relJump = prevOpcode(call);
                    AbstractInsnNode relLoad = prevOpcode(relJump);
                    AbstractInsnNode aload0 = nextOpcode(jump);
                    AbstractInsnNode iconst0 = nextOpcode(aload0);
                    AbstractInsnNode putf = nextOpcode(iconst0);
                    AbstractInsnNode ret = nextOpcode(putf);
                    AbstractInsnNode after = nextOpcode(ret);
                    TransportDevicePatch.require(relLoad instanceof VarInsnNode
                            && relLoad.getOpcode() == Opcodes.ILOAD && ((VarInsnNode)relLoad).var == 1
                            && relJump instanceof JumpInsnNode && relJump.getOpcode() == Opcodes.IFEQ
                            && nextOpcode(((JumpInsnNode)relJump).label) == after
                            && nextOpcode(((JumpInsnNode)jump).label) == after
                            && aload0 instanceof VarInsnNode
                            && aload0.getOpcode() == Opcodes.ALOAD && ((VarInsnNode)aload0).var == 0
                            && iconst0 != null && iconst0.getOpcode() == Opcodes.ICONST_0
                            && putf instanceof FieldInsnNode && putf.getOpcode() == Opcodes.PUTFIELD
                            && ((FieldInsnNode)putf).name.equals("sdsStatusChoiceLongPress")
                            && ret != null && ret.getOpcode() == Opcodes.RETURN,
                        "Reverse-check failed on US/EU VirtualGUIManager.setSDSStatusChoice guard");
                    m.instructions.remove(relLoad);
                    m.instructions.remove(relJump);
                    m.instructions.remove(call);
                    m.instructions.remove(jump);
                    m.instructions.remove(aload0);
                    m.instructions.remove(iconst0);
                    m.instructions.remove(putf);
                    m.instructions.remove(ret);
                } else {
                    AbstractInsnNode ret = nextOpcode(jump);
                    AbstractInsnNode after = nextOpcode(ret);
                    TransportDevicePatch.require(ret != null && ret.getOpcode() == Opcodes.RETURN
                            && nextOpcode(((JumpInsnNode)jump).label) == after,
                        "Reverse-check failed on CN VirtualGUIManager.setSDSStatusChoice guard");
                    m.instructions.remove(call);
                    m.instructions.remove(jump);
                    m.instructions.remove(ret);
                }
                reverted++;
            }
        }
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on VirtualGUIManager.setSDSStatusChoice: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside VirtualGUIManager.setSDSStatusChoice");
    }

    static byte[] patchKeyEventDistributor(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(kbdDistHashKnown(hash),
            "Unrecognized AbstractKeyEventDistributor class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(KBD_DIST),
            "Wrong AbstractKeyEventDistributor class name");
        c.version = Opcodes.V1_4;

        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("sendMessagesOnKeyPress") || !m.desc.equals("(I)V")) continue;
            TransportDevicePatch.require(m.tryCatchBlocks.isEmpty(),
                "Unexpected pre-existing try/catch blocks in AbstractKeyEventDistributor.sendMessagesOnKeyPress");
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.getOpcode() != Opcodes.INVOKEINTERFACE
                        || !call.owner.equals(MSG_DISTRIB)
                        || !call.name.equals("sendMessage")
                        || !call.desc.equals("(I)V")) {
                    continue;
                }
                AbstractInsnNode arg = prevOpcode(call);
                if (!(arg instanceof IntInsnNode) || arg.getOpcode() != Opcodes.BIPUSH
                        || ((IntInsnNode)arg).operand != 58) {
                    continue;
                }
                AbstractInsnNode getDist = prevOpcode(arg);
                AbstractInsnNode getFw = prevOpcode(getDist);
                AbstractInsnNode aload0 = prevOpcode(getFw);
                TransportDevicePatch.require(getDist instanceof MethodInsnNode
                        && ((MethodInsnNode)getDist).name.equals("getMsgDistrib")
                        && getFw instanceof FieldInsnNode
                        && ((FieldInsnNode)getFw).name.equals("fw")
                        && aload0 instanceof VarInsnNode
                        && aload0.getOpcode() == Opcodes.ALOAD && ((VarInsnNode)aload0).var == 0,
                    "Unexpected instruction sequence before sendMessage(58) in AbstractKeyEventDistributor");
                LabelNode skip = new LabelNode();
                InsnList guard = new InsnList();
                guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                    "shouldSuppressSdsStatusOverlay", "()Z", false));
                guard.add(new JumpInsnNode(Opcodes.IFNE, skip));
                m.instructions.insertBefore(aload0, guard);
                m.instructions.insert(call, skip);
                edits++;
            }
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 sendMessage(58) in AbstractKeyEventDistributor.sendMessagesOnKeyPress, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyKeyEventDistributorPreserved(input, result);
        return result;
    }

    static void verifyKeyEventDistributorPreserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = 0;
        for (MethodNode m : changed.methods) {
            if (!m.name.equals("sendMessagesOnKeyPress") || !m.desc.equals("(I)V")) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.getOpcode() != Opcodes.INVOKESTATIC
                        || !call.owner.equals(TM_SDS_HANDLER)
                        || !call.name.equals("shouldSuppressSdsStatusOverlay")) {
                    continue;
                }
                AbstractInsnNode jump = nextOpcode(call);
                AbstractInsnNode aload0 = nextOpcode(jump);
                AbstractInsnNode getFw = nextOpcode(aload0);
                AbstractInsnNode getDist = nextOpcode(getFw);
                AbstractInsnNode bipush58 = nextOpcode(getDist);
                AbstractInsnNode sendMsg = nextOpcode(bipush58);
                TransportDevicePatch.require(jump instanceof JumpInsnNode
                        && jump.getOpcode() == Opcodes.IFNE
                        && sendMsg instanceof MethodInsnNode
                        && ((MethodInsnNode)sendMsg).name.equals("sendMessage")
                        && bipush58 instanceof IntInsnNode && ((IntInsnNode)bipush58).operand == 58
                        && nextOpcode(((JumpInsnNode)jump).label) == nextOpcode(sendMsg),
                    "Reverse-check failed on AbstractKeyEventDistributor.sendMessagesOnKeyPress guard");
                m.instructions.remove(call);
                m.instructions.remove(jump);
                reverted++;
            }
        }
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on AbstractKeyEventDistributor: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside AbstractKeyEventDistributor.sendMessagesOnKeyPress");
    }

    static byte[] patchCombiAudioTimer(byte[] input) throws Exception {
        String hash = TransportDevicePatch.sha(input);
        TransportDevicePatch.require(combiAudioTimerHashKnown(hash),
            "Unrecognized CombiModuleAudio$1 class sha256=" + hash);
        ClassNode c = new ClassNode();
        new ClassReader(input).accept(c, 0);
        TransportDevicePatch.require(c.name.equals(COMBI_AUDIO_TIMER),
            "Wrong CombiModuleAudio$1 class name");
        c.version = Opcodes.V1_4;

        int edits = 0;
        for (MethodNode m : c.methods) {
            if (!m.name.equals("fireTimer") || !m.desc.equals("(Lde/audi/atip/timer/Timer;)V")) continue;
            TransportDevicePatch.require(m.tryCatchBlocks.isEmpty(),
                "Unexpected pre-existing try/catch blocks in CombiModuleAudio$1.fireTimer");
            LabelNode proceed = new LabelNode();
            InsnList guard = new InsnList();
            guard.add(new MethodInsnNode(Opcodes.INVOKESTATIC, TM_SDS_HANDLER,
                "shouldSuppressCombiReset", "()Z", false));
            guard.add(new JumpInsnNode(Opcodes.IFEQ, proceed));
            guard.add(new InsnNode(Opcodes.RETURN));
            guard.add(proceed);
            m.instructions.insert(guard);
            edits++;
        }
        TransportDevicePatch.require(edits == 1,
            "Expected 1 fireTimer in CombiModuleAudio$1, got " + edits);
        ClassWriter out = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        c.accept(out);
        byte[] result = out.toByteArray();
        verifyCombiAudioTimerPreserved(input, result);
        return result;
    }

    static void verifyCombiAudioTimerPreserved(byte[] input, byte[] output) {
        ClassNode original = new ClassNode(), changed = new ClassNode();
        new ClassReader(input).accept(original, 0);
        new ClassReader(output).accept(changed, 0);
        int reverted = 0;
        for (MethodNode m : changed.methods) {
            if (!m.name.equals("fireTimer") || !m.desc.equals("(Lde/audi/atip/timer/Timer;)V")) continue;
            for (AbstractInsnNode n : m.instructions.toArray()) {
                if (!(n instanceof MethodInsnNode)) continue;
                MethodInsnNode call = (MethodInsnNode)n;
                if (call.getOpcode() != Opcodes.INVOKESTATIC
                        || !call.owner.equals(TM_SDS_HANDLER)
                        || !call.name.equals("shouldSuppressCombiReset")) {
                    continue;
                }
                AbstractInsnNode jump = nextOpcode(call);
                AbstractInsnNode ret = nextOpcode(jump);
                TransportDevicePatch.require(jump instanceof JumpInsnNode
                        && jump.getOpcode() == Opcodes.IFEQ
                        && ret != null && ret.getOpcode() == Opcodes.RETURN
                        && nextOpcode(((JumpInsnNode)jump).label) == nextOpcode(ret),
                    "Reverse-check failed on CombiModuleAudio$1.fireTimer guard");
                m.instructions.remove(call);
                m.instructions.remove(jump);
                m.instructions.remove(ret);
                reverted++;
            }
        }
        TransportDevicePatch.require(reverted == 1,
            "Reverse-check failed on CombiModuleAudio$1.fireTimer: reverted=" + reverted);
        original.version = Opcodes.V1_4;
        ClassWriter wOrig = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        ClassWriter wChanged = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        original.accept(wOrig);
        changed.accept(wChanged);
        TransportDevicePatch.require(
            java.util.Arrays.equals(wOrig.toByteArray(), wChanged.toByteArray()),
            "Unexpected bytecode drift outside CombiModuleAudio$1.fireTimer");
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

            byte[] vguiOut = patchVirtualGuiManager(TransportDevicePatch.read(jar, VGUI_MGR));
            Path vguiDest = outDir.resolve(VGUI_MGR + ".class");
            Files.createDirectories(vguiDest.getParent());
            Files.write(vguiDest, vguiOut);

            byte[] kbdOut = patchKeyEventDistributor(TransportDevicePatch.read(jar, KBD_DIST));
            Path kbdDest = outDir.resolve(KBD_DIST + ".class");
            Files.createDirectories(kbdDest.getParent());
            Files.write(kbdDest, kbdOut);

            byte[] combiTimerOut = patchCombiAudioTimer(
                TransportDevicePatch.read(jar, COMBI_AUDIO_TIMER));
            Path combiTimerDest = outDir.resolve(COMBI_AUDIO_TIMER + ".class");
            Files.createDirectories(combiTimerDest.getParent());
            Files.write(combiTimerDest, combiTimerOut);
        }
    }
}

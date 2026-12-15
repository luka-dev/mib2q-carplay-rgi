import com.luka.carplay.telephony.CarPlaySystemSMM;
import com.luka.carplay.tone.SoundControlUi;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.log.LogChannel;
import de.audi.atip.log.LogChannelFactory;
import de.audi.tghu.system.sm.SystemSMM;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.evo.ScreenWidgetEVO;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import java.lang.reflect.*;
import java.util.Arrays;

/** The "CarPlay settings" row of Sound and its way into Connection manager, on each firmware's
 * own state tables: the stock system and Connection manager state machines are built for real
 * (their tables are plain data), only the framework services are substituted. */
public final class CarPlaySettingsJumpTest {
    static final int EV_CARPLAY = 2500228, EV_STOCK_JUMP = 2500011, ST_GLOBAL = 295, ST_JUMP = 260, TR_JUMP = 559;
    static int checks;
    static final LogChannel LOG = new LogChannel() {
        public void log(int a,String b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
        public void log(int a,int b,Object c,Object d,Object e,Object f,long g,long h,long i,int j,Throwable k) {}
    };
    static void check(boolean b,String message) { checks++; if (!b) throw new AssertionError(message); }
    static Field field(Class<?> c,String name) throws Exception {
        while(c != null) {
            try { Field f=c.getDeclaredField(name); f.setAccessible(true); return f; }
            catch(NoSuchFieldException e) { c=c.getSuperclass(); }
        }
        throw new NoSuchFieldException(name);
    }
    static Object get(Object o,String name) throws Exception { return field(o.getClass(),name).get(o); }
    @SuppressWarnings("unchecked")
    static <T> T proxy(Class<T> c,InvocationHandler h) {
        return (T)Proxy.newProxyInstance(c.getClassLoader(),new Class[]{c},h);
    }
    static int indexOf(int[] a,int v) { for(int i=0;i<a.length;i++) if(a[i]==v) return i; return -1; }

    public static void main(String[] args) throws Exception {
        IFrameworkAccess framework=proxy(IFrameworkAccess.class,(o,m,a)-> {
            if(m.getName().equals("getLogChannel")) return LOG;
            if(m.getReturnType()==int.class) return 1;
            if(m.getReturnType()==boolean.class) return false;
            return null;
        });
        AbstractWidget.setFrameworkAccess(framework);
        AbstractModelBank.initLogging(proxy(LogChannelFactory.class,(o,m,a)->LOG));

        // 1. the system state machine: one trigger and one transition more, nothing else moved
        SystemSMM stock=new SystemSMM(framework,0,"test");
        CarPlaySystemSMM ours=new CarPlaySystemSMM(framework,0,"test");
        int t=((Integer)get(ours,"trCarPlaySettings")).intValue();
        int[][] sEv=(int[][])get(stock,"stateTriggerEventList"), oEv=(int[][])get(ours,"stateTriggerEventList");
        int[][] sTr=(int[][])get(stock,"stateOutTransList"), oTr=(int[][])get(ours,"stateOutTransList");
        int[] sFlags=(int[])get(stock,"transFlagList"), oFlags=(int[])get(ours,"transFlagList");
        int[][] oTargets=(int[][])get(ours,"transTrgtStateList"), oTargetFlags=(int[][])get(ours,"transTrgtFlagList");
        check(t==sFlags.length,"the jump was not added: this firmware's system tables are not the ones the patch knows");
        check(oFlags.length==t+1 && oTargets.length==t+1 && oTargetFlags.length==t+1,"transition tables of different length");
        check(Arrays.equals(Arrays.copyOf(oFlags,t),sFlags),"a stock transition's flags changed");
        check(Arrays.deepEquals(Arrays.copyOf(oTargets,t),(int[][])get(stock,"transTrgtStateList")),"a stock transition's target changed");
        check(Arrays.equals(oTargets[t],new int[]{ST_JUMP}) && (oFlags[t]&8)==8,"the new transition does not lead to the jump state with an action");
        for(int s=0;s<sEv.length;s++) {
            if(s==ST_GLOBAL) continue;
            check(Arrays.equals(sEv[s],oEv[s]) && Arrays.equals(sTr[s],oTr[s]),"state "+s+" changed");
        }
        int n=sEv[ST_GLOBAL].length;
        check(oEv[ST_GLOBAL].length==n+1 && oTr[ST_GLOBAL].length==n+1,"global state lists of the wrong length");
        check(Arrays.equals(Arrays.copyOf(oEv[ST_GLOBAL],n),sEv[ST_GLOBAL]) && Arrays.equals(Arrays.copyOf(oTr[ST_GLOBAL],n),sTr[ST_GLOBAL]),"a stock global trigger moved");
        check(oEv[ST_GLOBAL][n]==EV_CARPLAY && oTr[ST_GLOBAL][n]==t,"the CarPlay trigger is not the added one");
        check(ours.getTransition(t)!=null && stock.getTransition(t)==null,"the interpreter cannot fetch the new transition");
        // the stock jump it rides on
        int stockJump=sTr[ST_GLOBAL][indexOf(sEv[ST_GLOBAL],EV_STOCK_JUMP)];
        check(Arrays.equals(((int[][])get(stock,"transTrgtStateList"))[stockJump],new int[]{ST_JUMP}),"stock jump target");
        check(stock.getTransIncludeJumpEvent(TR_JUMP)==EV_STOCK_JUMP,"stock include-jump event");

        // 2. which event the include is entered with
        check(ours.getTransIncludeJumpEvent(TR_JUMP)==EV_STOCK_JUMP,"a stock jump got our event");
        ours.execTransitionAction(null,t,0);
        check(ours.getTransIncludeJumpEvent(TR_JUMP)==EV_CARPLAY,"our jump did not get the CarPlay event");
        check(ours.getTransIncludeJumpEvent(TR_JUMP)==EV_STOCK_JUMP,"the CarPlay event stuck to the next stock jump");
        check(ours.getTransIncludeJumpEvent(TR_JUMP-1)==stock.getTransIncludeJumpEvent(TR_JUMP-1),"another transition's jump event changed");
        // Connection manager was not bound, nobody asked: a stock jump much later is still a stock jump
        ours.execTransitionAction(null,t,0);
        Field at=field(ours.getClass(),"toCarPlaySettingsAt");
        check(at.getLong(ours)!=0,"our transition left no mark");
        at.setLong(ours,System.currentTimeMillis()-60000L);
        check(ours.getTransIncludeJumpEvent(TR_JUMP)==EV_STOCK_JUMP,"a stale mark sent a stock jump to CarPlay settings");
        check(at.getLong(ours)==0,"the stale mark was not dropped");
        check(Arrays.equals(oTargetFlags[t],new int[]{0}),"the new transition's target flags");
        check(Arrays.deepEquals(Arrays.copyOf(oTargetFlags,t),(int[][])get(stock,"transTrgtFlagList")),"a stock transition's target flags changed");

        // 3. Connection manager takes that event at its include state ("connectivityCenter")
        Class<?> cmClass=Class.forName("de.audi.tghu.connectivity.sm.ConnectivitySMM");
        Object cm=null;
        Constructor<?>[] cs=cmClass.getConstructors();
        for(int i=0;i<cs.length && cm==null;i++) {
            Class<?>[] p=cs[i].getParameterTypes();
            if(p.length==3 && p[0]==IFrameworkAccess.class) cm=cs[i].newInstance(framework,Integer.valueOf(0),"test");
        }
        check(cm!=null,"no ConnectivitySMM(framework, terminal, name)");
        String[] labels=(String[])get(cm,"extStateLabelList"); int[] ids=(int[])get(cm,"extStateIDList");
        int center=-1;
        for(int i=0;i<labels.length;i++) if("connectivityCenter".equals(labels[i])) center=ids[i];
        check(center>=0,"Connection manager exports no connectivityCenter");
        int[] cmEv=((int[][])get(cm,"stateTriggerEventList"))[center%100000];
        check(cmEv!=null && indexOf(cmEv,EV_CARPLAY)>=0,"connectivityCenter does not take the CarPlay event");

        // 4. the row: last in Sound, a submenu firing that event; no stock submenu row to copy = no row
        Method add=Class.forName("com.luka.carplay.tone.SoundControlUi$Factory")
            .getDeclaredMethod("addCarPlaySettingsRow",new Class[]{Screen.class});
        add.setAccessible(true);
        for(int withRef=1;withRef>=0;withRef--) {
            MenuController menu=new MenuController();
            ScreenWidgetEVO screen=new ScreenWidgetEVO(1000005);
            ContainerController main=new ContainerController(); main.add(menu); screen.add(main,1);
            MenuItemController first=new MenuItemController(), effects=new MenuItemController();
            effects.setRenderer(new CompositeRendererHigh(effects));
            effects.setBitmaps(new int[]{39,39,39,39}); effects.setWidgetID(4);
            if(withRef==1) effects.setEvent(1000012);
            menu.add(first); menu.add(effects); menu.add(new ContainerController(),7);   // a decoration after the rows
            screen.setViews(new int[]{1000018},new HMIView[][]{new HMIView[]{first}});
            int before=menu.getChildrenSize();
            add.invoke(null,screen);
            if(withRef==0) { check(menu.getChildrenSize()==before,"a row was added without a stock row to copy"); continue; }
            check(menu.getChildrenSize()==before+1,"no row added");
            MenuItemController row=(MenuItemController)menu.getChild(menu.getChildren().indexOf(effects)+1);
            check(row.getEvent()==EV_CARPLAY && SoundControlUi.EVENT_CARPLAY_SETTINGS==EV_CARPLAY,"the row fires another event");
            check(row.getType()==MenuItemController.TYPE_SUBMENU && row.getLabelId()==SoundControlUi.TEXT_CARPLAY_SETTINGS,"not a labelled submenu row");
            check(Arrays.equals(row.getBitmapIndices(),new int[]{39,39,39,39}) && row.getWidgetID()==4,"does not look like the stock submenu rows");
            check(menu.getChildren().indexOf(first)==0 && menu.getChildren().indexOf(effects)==1,"stock rows moved");
            // 5. Round-trip Back: verify SMEventSystem.HK_RETURN == 1741 in stock lsd.jar and row click arms return-to-Tone
            Class<?> smSys = Class.forName("de.audi.atip.statemachine.SMEventSystem");
            int hkReturn = smSys.getField("HK_RETURN").getInt(null);
            check(hkReturn == 1741, "stock SMEventSystem.HK_RETURN must be 1741, got " + hkReturn);
            Field enteredField = field(Class.forName("com.luka.carplay.connectivity.CarPlaySettingsUi"), "enteredFromToneAtMs");
            enteredField.setLong(null, 0L);
            row.setEnabled(true);
            try { row.keyPressed(new de.audi.atip.hmi.event.KeyEvent(null, de.audi.atip.hmi.event.KeyEvent.KEY_PRESSED, 17, 0)); }
            catch (Throwable ignored) {}
            check(enteredField.getLong(null) > 0L, "clicking Sound->CarPlay settings row must arm enteredFromToneAtMs");
            enteredField.setLong(null, 0L);
        }
        System.out.println("CarPlaySettingsJumpTest: PASS ("+checks+" checks; system tables otherwise stock, jump event once, Connection manager accepts it, Sound row & Back return-to-Tone)");
    }
}

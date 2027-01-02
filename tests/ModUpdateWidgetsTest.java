import com.luka.carplay.connectivity.CarPlaySettingsUi;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.view.Screen;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.evo.ScreenWidgetEVO;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

/** Real settings factory and reconstructed stock widgets. No native graphics.
 * --live uses the isolated lab service for entry and a round trip via BACK. */
public final class ModUpdateWidgetsTest {
    private static void check(boolean ok, String cause) {
        if (!ok) throw new AssertionError(cause);
    }

    private static void press(MenuItemController item, int code) {
        KeyEvent event = new KeyEvent(null, KeyEvent.KEY_PRESSED, code, 0);
        item.keyPressed(event);
        check(event.isConsumed(), "unhandled key");
    }

    public static void main(String[] args) throws Exception {
        CarPlaySettingsAvailabilityTest.setup();
        final LinkedBlockingQueue<RunnableEvent> queue = new LinkedBlockingQueue<>();
        EventDispatcher dispatcher = CarPlaySettingsAvailabilityTest.proxy(EventDispatcher.class, (o, m, a) -> {
            if (m.getName().equals("isDispatchThread")) return true;
            if (m.getName().equals("postEvent")) { queue.add((RunnableEvent)a[0]); return null; }
            throw new AssertionError(m.getName());
        });
        IFrameworkAccess orig = CarPlaySettingsAvailabilityTest.framework;
        HMIService hmi = CarPlaySettingsAvailabilityTest.proxy(HMIService.class, (o, m, a) ->
            m.getName().equals("getEventDispatcher") ? dispatcher : m.invoke(orig.getHMIService(), a));
        IFrameworkAccess fw = CarPlaySettingsAvailabilityTest.proxy(IFrameworkAccess.class, (o, m, a) -> {
            if (m.getName().equals("getHMIService")) return hmi;
            if (m.getName().equals("getBundleCxt")) return null;
            return m.invoke(orig, a);
        });
        AbstractWidget.setFrameworkAccess(fw);
        ScreenWidgetEVO screen = new ScreenWidgetEVO(2500140);
        MenuController menu = new MenuController();
        ContainerController main = new ContainerController();
        main.add(menu);
        screen.add(main, 1);
        Object factory = CarPlaySettingsUi.newFactory(fw);
        CarPlaySettingsAvailabilityTest.invoke(factory, "buildCarPlaySettingsScreen",
            new Class[]{Screen.class, int.class}, screen, 0);
        AbstractWidget[] saved = new AbstractWidget[menu.getChildrenSize()];
        Object nav = null;
        for (int i = 0; i < saved.length; i++) {
            AbstractWidget item = saved[i] = menu.getChild(i);
            if (item instanceof MenuItemController
                    && ((MenuItemController)item).getLabelId() == CarPlaySettingsUi.TEXT_FAV_BUTTONS)
                nav = CarPlaySettingsAvailabilityTest.field(item.getClass(), "owner").get(item);
        }
        check(nav != null, "missing AppLinks navigation");
        check(CarPlaySettingsAvailabilityTest.field(nav.getClass(), "updateEntry").get(nav) == null, "default on");
        Path file = Files.createTempFile("update-menu", ".env");
        try {
            for (String value : new String[]{"", "0", "false", "10", "1"}) {
                Files.write(file, ("export CARPLAY_UPDATE_MANAGER=" + value + "\n").getBytes("US-ASCII"));
                CarPlaySettingsAvailabilityTest.invoke(factory, "addUpdateRow",
                    new Class[]{MenuController.class, nav.getClass(), int.class, String.class},
                    menu, nav, saved.length, file.toString());
                check(menu.getChildrenSize() == saved.length + (value.equals("1") ? 1 : 0), "explicit opt-in");
            }
        } finally { Files.delete(file); }
        MenuItemController entry = (MenuItemController)menu.getChild(saved.length);
        check(entry.getType() == MenuItemController.TYPE_SUBMENU, "entry type");
        check("Software update".equals(CarPlaySettingsAvailabilityTest.invoke(factory, "getText",
            new Class[]{int.class}, entry.getLabelId())), "localized label");
        check(CarPlaySettingsAvailabilityTest.field(nav.getClass(), "update").get(nav) == null, "eager session");
        if (args.length == 1 && args[0].equals("--live")) {
            CarPlaySettingsAvailabilityTest.put(screen.getClass(), screen, "connected", true);
            press(entry, 17);
            RunnableEvent posted = queue.poll(8, TimeUnit.SECONDS);
            check(posted != null, "menu worker did not run");
            posted.getRunnable().run();
            check(menu.getChildrenSize() > 5, "no live menu");
            MenuItemController first = (MenuItemController)menu.getChild(0);
            check("Test mode".equals(CarPlaySettingsAvailabilityTest.invoke(factory, "getText",
                new Class[]{int.class}, first.getLabelId())), "unexpected lab state");
            press(first, KeyEvent.KEY_BACK);
            check(menu.getChildrenSize() == saved.length + 1 && menu.getChild(saved.length) == entry,
                  "missing entry after BACK");
            for (int i = 0; i < saved.length; i++) check(menu.getChild(i) == saved[i], "replaced stock row " + i);
            check(CarPlaySettingsAvailabilityTest.field(nav.getClass(), "update").get(nav) == null, "leaked session");
            System.out.println("PASS OK -> worker -> HMI queue -> live menu -> BACK, original widgets restored");
        }
        System.out.println("ModUpdateWidgetsTest: PASS default off, explicit value, submenu label, no eager session");
    }
}

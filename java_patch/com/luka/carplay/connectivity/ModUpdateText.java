/* Dynamic EVO High labels in the hook JAR. Opt-in must not change lang_data.zip
 * or claim archived Connectivity slots. Match upmix_lang's locale aliases. */
package com.luka.carplay.connectivity;

import de.audi.atip.base.IFrameworkAccess;
import java.util.Locale;

final class ModUpdateText {
    static final int TITLE_ID = 2501699; // before the AppLinks dynamic range
    static final int TITLE = 0;
    static final int WAIT = 1;
    static final int BACK = 2;
    static final int STOPPED = 3;
    static final int UNAVAILABLE = 4;
    static final int REFRESH = 5;
    static final int LAB = 6;
    static final int WORKSPACE = 7;
    static final int RESTART = 8;
    static final int CANCEL = 9;
    static final int CONFIRM = 10;
    static final int CLEANUP = 11;
    static final int EMPTY = 12;
    static final int CODE = 13;
    static final int RESULT = 14;
    static final int PAIR = 15;
    static final int INSTALL = 16;
    static final int TRANSFER = 17;
    static final int CHECK = 18;
    static final int BLOCKED = 19;
    static final int REBOOT = 20;
    static final int HISTORY = 21;
    static final int ROLLBACK = 22;
    static final int INTERNAL = 23;
    static final int SD1 = 24;
    static final int SD2 = 25;
    static final int WIFI1 = 26;
    static final int WIFI2 = 27;

    static String[] forHmi(IFrameworkAccess fw) {
        try {
            Locale loc = fw.getLanguageMgr().getCurrentLanguage("LANG_COMPONENT_HMI").getLocale();
            return forLocale(loc.toString());
        } catch (Throwable unavailable) { return forLocale("en"); }
    }

    static String[] forLocale(String locale) {
        String lang = locale.length() >= 2 ? locale.substring(0, 2) : "en";
        if ("ua".equals(lang)) lang = "uk";
        if ("zh_HK".equals(locale)) lang = locale;
        if ("ru".equals(lang)) return new String[] {
            "Обновление мода", "Подождите", "Назад", "Проверьте стоянку и питание",
            "Служба недоступна", "Обновить экран", "Тестовый режим", "Создать временные файлы на",
            "CarPlay будет отключён", "Отмена", "Подтвердить", "Требуется очистка",
            "Нет записей", "Код", "Результат на телефоне", "Подтвердить телефон",
            "Установить и перезапустить MMI", "Передача", "Проверить пакет", "Установка заблокирована",
            "Нужен перезапуск", "История обновлений", "Вернуть прежнюю версию", "Wi-Fi > Внутренняя память",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("uk".equals(lang)) return new String[] {
            "Оновлення мода", "Зачекайте", "Назад", "Перевірте стоянку та живлення",
            "Служба недоступна", "Оновити екран", "Тестовий режим", "Створити тимчасові файли на",
            "CarPlay буде відключено", "Скасувати", "Підтвердити", "Потрібне очищення",
            "Немає записів", "Код", "Результат на телефоні", "Підтвердити телефон",
            "Встановити й перезапустити MMI", "Передача", "Перевірити пакет", "Встановлення заблоковано",
            "Потрібен перезапуск", "Історія оновлень", "Повернути попередню версію", "Wi-Fi > Внутрішня пам’ять",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("de".equals(lang)) return new String[] {
            "Softwareaktualisierung", "Bitte warten", "Zurück", "Parkstellung und Strom prüfen",
            "Dienst nicht verfügbar", "Aktualisieren", "Testmodus", "Temporäre Dateien erstellen auf",
            "CarPlay wird beendet", "Abbrechen", "Bestätigen", "Bereinigung erforderlich",
            "Keine Einträge", "Code", "Ergebnis auf dem Telefon", "Telefon bestätigen",
            "Installieren und MMI neu starten", "Übertragung", "Paket prüfen", "Installation gesperrt",
            "Neustart erforderlich", "Updateverlauf", "Vorige Version wiederherstellen", "WLAN > Interner Speicher",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("ar".equals(lang)) return new String[] {
            "تحديث البرنامج", "يرجى الانتظار", "رجوع", "تحقق من الوقوف والطاقة",
            "الخدمة غير متاحة", "تحديث", "وضع الاختبار", "إنشاء ملفات مؤقتة على",
            "سيتوقف CarPlay", "إلغاء", "تأكيد", "يلزم التنظيف",
            "لا توجد إدخالات", "الرمز", "عرض النتيجة على الهاتف", "تأكيد الهاتف",
            "تثبيت وإعادة تشغيل MMI", "نقل", "التحقق من الحزمة", "التثبيت محظور",
            "تلزم إعادة التشغيل", "سجل التحديثات", "استعادة الإصدار السابق", "Wi-Fi > التخزين الداخلي",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("cs".equals(lang)) return new String[] {
            "Aktualizace softwaru", "Čekejte prosím", "Zpět", "Zkontrolujte parkování a napájení",
            "Služba není dostupná", "Obnovit", "Testovací režim", "Vytvořit dočasné soubory na",
            "CarPlay se ukončí", "Zrušit", "Potvrdit", "Nutné vyčištění",
            "Žádné položky", "Kód", "Zobrazit výsledek na telefonu", "Schválit telefon",
            "Instalovat a restartovat MMI", "Přenos", "Ověřit balíček", "Instalace blokována",
            "Nutný restart", "Historie aktualizací", "Obnovit předchozí verzi", "Wi-Fi > Interní úložiště",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("da".equals(lang)) return new String[] {
            "Softwareopdatering", "Vent venligst", "Tilbage", "Kontrollér parkering og strøm",
            "Tjeneste ikke tilgængelig", "Opdater", "Testtilstand", "Opret midlertidige filer på",
            "CarPlay stopper", "Annuller", "Bekræft", "Oprydning kræves",
            "Ingen poster", "Kode", "Vis resultat på telefon", "Godkend telefon",
            "Installer og genstart MMI", "Overførsel", "Kontrollér pakke", "Installation blokeret",
            "Genstart kræves", "Opdateringshistorik", "Gendan tidligere version", "Wi-Fi > Intern lagerplads",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("el".equals(lang)) return new String[] {
            "Ενημέρωση λογισμικού", "Περιμένετε", "Πίσω", "Ελέγξτε στάθμευση και τροφοδοσία",
            "Η υπηρεσία δεν είναι διαθέσιμη", "Ανανέωση", "Δοκιμαστική λειτουργία", "Δημιουργία προσωρινών αρχείων σε",
            "Το CarPlay θα σταματήσει", "Ακύρωση", "Επιβεβαίωση", "Απαιτείται εκκαθάριση",
            "Δεν υπάρχουν καταχωρίσεις", "Κωδικός", "Αποτέλεσμα στο τηλέφωνο", "Έγκριση τηλεφώνου",
            "Εγκατάσταση και επανεκκίνηση MMI", "Μεταφορά", "Έλεγχος πακέτου", "Η εγκατάσταση αποκλείστηκε",
            "Απαιτείται επανεκκίνηση", "Ιστορικό ενημερώσεων", "Επαναφορά προηγούμενης έκδοσης", "Wi-Fi > Εσωτερική μνήμη",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("es".equals(lang)) return new String[] {
            "Actualización de software", "Espere", "Atrás", "Revise estacionamiento y energía",
            "Servicio no disponible", "Actualizar", "Modo de prueba", "Crear archivos temporales en",
            "Se detendrá CarPlay", "Cancelar", "Confirmar", "Se requiere limpieza",
            "Sin entradas", "Código", "Ver resultado en el teléfono", "Autorizar teléfono",
            "Instalar y reiniciar MMI", "Transferencia", "Verificar paquete", "Instalación bloqueada",
            "Reinicio necesario", "Historial de actualizaciones", "Restaurar versión anterior", "Wi-Fi > Memoria interna",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("fi".equals(lang)) return new String[] {
            "Ohjelmistopäivitys", "Odota", "Takaisin", "Tarkista pysäköinti ja virta",
            "Palvelu ei käytettävissä", "Päivitä", "Testitila", "Luo väliaikaistiedostot kortille",
            "CarPlay pysähtyy", "Peruuta", "Vahvista", "Siivous vaaditaan",
            "Ei merkintöjä", "Koodi", "Näytä tulos puhelimessa", "Hyväksy puhelin",
            "Asenna ja käynnistä MMI uudelleen", "Siirto", "Tarkista paketti", "Asennus estetty",
            "Käynnistä uudelleen", "Päivityshistoria", "Palauta aiempi versio", "Wi-Fi > Sisäinen muisti",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("fr".equals(lang)) return new String[] {
            "Mise à jour du logiciel", "Patientez", "Retour", "Vérifier stationnement et courant",
            "Service indisponible", "Actualiser", "Mode test", "Créer des fichiers temporaires sur",
            "CarPlay va s’arrêter", "Annuler", "Confirmer", "Nettoyage requis",
            "Aucune entrée", "Code", "Voir le résultat sur le téléphone", "Autoriser le téléphone",
            "Installer et redémarrer le MMI", "Transfert", "Vérifier le paquet", "Installation bloquée",
            "Redémarrage requis", "Historique des mises à jour", "Rétablir la version précédente", "Wi-Fi > Stockage interne",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("hu".equals(lang)) return new String[] {
            "Szoftverfrissítés", "Kérem, várjon", "Vissza", "Ellenőrizze a parkolást és a tápot",
            "A szolgáltatás nem elérhető", "Frissítés", "Tesztmód", "Ideiglenes fájlok létrehozása itt",
            "A CarPlay leáll", "Mégse", "Megerősítés", "Tisztítás szükséges",
            "Nincs bejegyzés", "Kód", "Eredmény a telefonon", "Telefon jóváhagyása",
            "Telepítés és az MMI újraindítása", "Átvitel", "Csomag ellenőrzése", "Telepítés letiltva",
            "Újraindítás szükséges", "Frissítési előzmények", "Előző verzió visszaállítása", "Wi-Fi > Belső tárhely",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("it".equals(lang)) return new String[] {
            "Aggiornamento software", "Attendere", "Indietro", "Verificare sosta e alimentazione",
            "Servizio non disponibile", "Aggiorna", "Modalità di prova", "Crea file temporanei su",
            "CarPlay verrà interrotto", "Annulla", "Conferma", "Pulizia necessaria",
            "Nessuna voce", "Codice", "Risultato sul telefono", "Autorizza telefono",
            "Installa e riavvia MMI", "Trasferimento", "Verifica pacchetto", "Installazione bloccata",
            "Riavvio necessario", "Cronologia aggiornamenti", "Ripristina versione precedente", "Wi-Fi > Memoria interna",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("ja".equals(lang)) return new String[] {
            "ソフトウェア更新", "お待ちください", "戻る", "停車状態と電源を確認してください",
            "サービスを利用できません", "再読み込み", "テストモード", "一時ファイルを作成",
            "CarPlay が停止します", "キャンセル", "確認", "一時ファイルの削除が必要です",
            "項目なし", "コード", "スマートフォンで結果を表示", "スマートフォンを承認",
            "インストールし MMI を再起動", "転送", "パッケージを検証", "インストール不可",
            "再起動が必要です", "更新履歴", "以前のバージョンに戻す", "Wi-Fi > 内部ストレージ",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("ms".equals(lang)) return new String[] {
            "Kemas kini perisian", "Sila tunggu", "Kembali", "Semak parkir dan kuasa",
            "Perkhidmatan tidak tersedia", "Muat semula", "Mod ujian", "Cipta fail sementara pada",
            "CarPlay akan berhenti", "Batal", "Sahkan", "Pembersihan diperlukan",
            "Tiada rekod", "Kod", "Lihat hasil pada telefon", "Benarkan telefon",
            "Pasang dan mulakan semula MMI", "Pemindahan", "Sahkan pakej", "Pemasangan disekat",
            "Perlu dimulakan semula", "Sejarah kemas kini", "Pulihkan versi terdahulu", "Wi-Fi > Storan dalaman",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("nb".equals(lang)) return new String[] {
            "Programvareoppdatering", "Vennligst vent", "Tilbake", "Sjekk parkering og strøm",
            "Tjenesten er utilgjengelig", "Oppdater", "Testmodus", "Opprett midlertidige filer på",
            "CarPlay stopper", "Avbryt", "Bekreft", "Opprydding kreves",
            "Ingen oppføringer", "Kode", "Vis resultat på telefonen", "Godkjenn telefon",
            "Installer og start MMI på nytt", "Overføring", "Kontroller pakke", "Installasjon blokkert",
            "Omstart kreves", "Oppdateringslogg", "Gjenopprett forrige versjon", "Wi-Fi > Intern lagring",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("nl".equals(lang)) return new String[] {
            "Software-update", "Even geduld", "Terug", "Controleer parkeerstand en voeding",
            "Dienst niet beschikbaar", "Vernieuwen", "Testmodus", "Tijdelijke bestanden maken op",
            "CarPlay stopt", "Annuleren", "Bevestigen", "Opschonen vereist",
            "Geen items", "Code", "Resultaat op telefoon bekijken", "Telefoon goedkeuren",
            "Installeren en MMI herstarten", "Overdracht", "Pakket controleren", "Installatie geblokkeerd",
            "Herstart vereist", "Updategeschiedenis", "Vorige versie herstellen", "Wi-Fi > Intern geheugen",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("pl".equals(lang)) return new String[] {
            "Aktualizacja oprogramowania", "Proszę czekać", "Wstecz", "Sprawdź postój i zasilanie",
            "Usługa niedostępna", "Odśwież", "Tryb testowy", "Utwórz pliki tymczasowe na",
            "CarPlay zostanie zatrzymany", "Anuluj", "Potwierdź", "Wymagane czyszczenie",
            "Brak wpisów", "Kod", "Pokaż wynik na telefonie", "Zatwierdź telefon",
            "Zainstaluj i uruchom MMI ponownie", "Przesyłanie", "Sprawdź pakiet", "Instalacja zablokowana",
            "Wymagany restart", "Historia aktualizacji", "Przywróć poprzednią wersję", "Wi-Fi > Pamięć wewnętrzna",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("pt".equals(lang)) return new String[] {
            "Atualização de software", "Aguarde", "Voltar", "Verifique estacionamento e energia",
            "Serviço indisponível", "Atualizar", "Modo de teste", "Criar ficheiros temporários em",
            "O CarPlay vai parar", "Cancelar", "Confirmar", "Limpeza necessária",
            "Sem registos", "Código", "Ver resultado no telefone", "Autorizar telefone",
            "Instalar e reiniciar o MMI", "Transferência", "Verificar pacote", "Instalação bloqueada",
            "Reinício necessário", "Histórico de atualizações", "Restaurar versão anterior", "Wi-Fi > Memória interna",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("ro".equals(lang)) return new String[] {
            "Actualizare software", "Așteptați", "Înapoi", "Verificați parcarea și alimentarea",
            "Serviciu indisponibil", "Reîmprospătare", "Mod de testare", "Creați fișiere temporare pe",
            "CarPlay se va opri", "Anulare", "Confirmare", "Curățare necesară",
            "Nicio intrare", "Cod", "Vedeți rezultatul pe telefon", "Autorizați telefonul",
            "Instalare și repornire MMI", "Transfer", "Verificați pachetul", "Instalare blocată",
            "Repornire necesară", "Istoric actualizări", "Restabiliți versiunea anterioară", "Wi-Fi > Memorie internă",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("sl".equals(lang)) return new String[] {
            "Posodobitev programske opreme", "Počakajte", "Nazaj", "Preverite parkiranje in napajanje",
            "Storitev ni na voljo", "Osveži", "Preizkusni način", "Ustvari začasne datoteke na",
            "CarPlay se bo ustavil", "Prekliči", "Potrdi", "Potrebno je čiščenje",
            "Ni vnosov", "Koda", "Prikaz rezultata na telefonu", "Odobri telefon",
            "Namesti in znova zaženi MMI", "Prenos", "Preveri paket", "Namestitev blokirana",
            "Potreben je ponovni zagon", "Zgodovina posodobitev", "Obnovi prejšnjo različico", "Wi-Fi > Notranji pomnilnik",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("sv".equals(lang)) return new String[] {
            "Programuppdatering", "Vänta", "Tillbaka", "Kontrollera parkering och ström",
            "Tjänsten är inte tillgänglig", "Uppdatera", "Testläge", "Skapa tillfälliga filer på",
            "CarPlay kommer att stoppas", "Avbryt", "Bekräfta", "Rensning krävs",
            "Inga poster", "Kod", "Visa resultat på telefonen", "Godkänn telefon",
            "Installera och starta om MMI", "Överföring", "Kontrollera paket", "Installation blockerad",
            "Omstart krävs", "Uppdateringshistorik", "Återställ föregående version", "Wi-Fi > Intern lagring",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("tr".equals(lang)) return new String[] {
            "Yazılım güncellemesi", "Lütfen bekleyin", "Geri", "Park ve güç durumunu kontrol edin",
            "Hizmet kullanılamıyor", "Yenile", "Test modu", "Geçici dosyaların konumu",
            "CarPlay durdurulacak", "İptal", "Onayla", "Temizleme gerekli",
            "Kayıt yok", "Kod", "Sonucu telefonda göster", "Telefonu onayla",
            "Yükle ve MMI'ı yeniden başlat", "Aktarım", "Paketi doğrula", "Yükleme engellendi",
            "Yeniden başlatma gerekli", "Güncelleme geçmişi", "Önceki sürümü geri yükle", "Wi-Fi > Dahili depolama",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("zh".equals(lang)) return new String[] {
            "软件更新", "请稍候", "返回", "请检查驻车状态和电源",
            "服务不可用", "刷新", "测试模式", "创建临时文件至",
            "CarPlay 将停止", "取消", "确认", "需要清理",
            "暂无记录", "验证码", "在手机上查看结果", "批准手机连接",
            "安装并重启 MMI", "传输", "验证更新包", "已禁止安装",
            "需要重启", "更新历史", "恢复上一版本", "Wi-Fi > 内部存储",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        if ("zh_HK".equals(lang)) return new String[] {
            "軟件更新", "請稍候", "返回", "請檢查泊車狀態及電源",
            "服務無法使用", "重新整理", "測試模式", "建立暫存檔案至",
            "CarPlay 將會停止", "取消", "確認", "需要清理",
            "暫無記錄", "驗證碼", "在手機上查看結果", "批准手機連接",
            "安裝並重新啟動 MMI", "傳輸", "驗證更新套件", "已禁止安裝",
            "需要重新啟動", "更新記錄", "還原上一版本", "Wi-Fi > 內部儲存",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
        return new String[] {
            "Software update", "Please wait", "Back", "Check parking and power",
            "Service unavailable", "Refresh", "Test mode", "Create temporary files on",
            "CarPlay will stop", "Cancel", "Confirm", "Cleanup required",
            "No entries", "Code", "View result on phone", "Approve phone",
            "Install and restart MMI", "Transfer", "Verify package", "Installation blocked",
            "Restart required", "Update history", "Restore previous version", "Wi-Fi > Internal storage",
            "SD1", "SD2", "Wi-Fi > SD1", "Wi-Fi > SD2"
        };
    }

    private ModUpdateText() { }
}

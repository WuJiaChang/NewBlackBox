package top.niunaijun.blackbox.utils;

import top.niunaijun.blackbox.BlackBoxCore;

/**
 * 20261231: 按 BlackBox 虚拟 userId 派生稳定的设备指纹伪值。
 * 所有值由 (userId + salt) 经 MD5 确定性生成，同一用户每次启动完全一致，
 * 不同用户之间互不相同；IMEI/IMSI/MEID 严格遵循真实格式且三者互不相等，
 * 避免企业服务端因 "IMEI==IMSI==MEID 且非 15 位数字" 直接拒单。
 */
public final class DeviceFingerprint {
    private static final String SEED = "blackbox.fp.v1.u";

    private DeviceFingerprint() {
    }

    public static int userId() {
        try {
            int u = BlackBoxCore.getUserId();
            return u < 0 ? 0 : u;
        } catch (Throwable t) {
            return 0;
        }
    }

    private static String digest(String salt) {
        String s = Md5Utils.md5(SEED + userId() + "." + salt);
        return s == null ? "00000000000000000000000000000000" : s;
    }

    /** Settings.Secure.ANDROID_ID：16 位小写 hex */
    public static String androidId() {
        return digest("android_id").substring(0, 16);
    }

    /** Build.SERIAL / getSerialForPackage：16 位大写 hex */
    public static String serial() {
        return digest("serial").substring(0, 16).toUpperCase();
    }

    /** IMEI：15 位纯数字，末位为 Luhn 校验位 */
    public static String imei() {
        String d = digest("imei");
        StringBuilder sb = new StringBuilder(15);
        for (int i = 0; i < 14; i++) {
            char c = d.charAt(i);
            sb.append((c - '0') % 10);
        }
        sb.append(luhn(sb.toString()));
        return sb.toString();
    }

    /** MEID：14 位大写 hex（不含校验位，与 IMEI 位数/字符集区分） */
    public static String meid() {
        return digest("meid").substring(0, 14).toUpperCase();
    }

    /** IMSI：15 位纯数字，MCC=460 / MNC=00 开头，与 IMEI 不同 */
    public static String imsi() {
        String d = digest("imsi");
        StringBuilder sb = new StringBuilder(15);
        sb.append("46000");
        for (int i = 0; i < 10; i++) {
            char c = d.charAt(i);
            sb.append((c - '0') % 10);
        }
        return sb.toString();
    }

    private static char luhn(String first14) {
        int sum = 0;
        for (int i = 0; i < 14; i++) {
            int n = first14.charAt(i) - '0';
            if ((i & 1) == 0) {
                n *= 2;
                if (n > 9) n -= 9;
            }
            sum += n;
        }
        return (char) ('0' + ((10 - (sum % 10)) % 10));
    }
}

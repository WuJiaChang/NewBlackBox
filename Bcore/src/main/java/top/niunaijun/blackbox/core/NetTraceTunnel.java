package top.niunaijun.blackbox.core;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;

/**
 * 诊断用 CONNECT 隧道：把客体进程的 HTTP/HTTPS 流量引到本机端口做纯转发，
 * 只记录目标主机与成败（[PROXY] 行进 trace），不解密不改包 —— TLS 端到端、
 * 证书固定不受影响。仅对指定包开启，其他 App（如夸克）流量完全不经过它。
 */
public final class NetTraceTunnel {

    private static volatile boolean sStarted;

    public static synchronized void start(String guestPkg) {
        if (sStarted) {
            return;
        }
        if (!"com.mobile.zcfwnew".equals(guestPkg)) {
            return;
        }
        try {
            ServerSocket ss = new ServerSocket();
            ss.bind(new InetSocketAddress("127.0.0.1", 0));
            int port = ss.getLocalPort();
            System.setProperty("http.proxyHost", "127.0.0.1");
            System.setProperty("http.proxyPort", String.valueOf(port));
            System.setProperty("https.proxyHost", "127.0.0.1");
            System.setProperty("https.proxyPort", String.valueOf(port));
            System.setProperty("http.nonProxyHosts", "localhost|127.0.0.1");
            Thread t = new Thread(() -> {
                while (true) {
                    try {
                        Socket c = ss.accept();
                        Thread h = new Thread(() -> handle(c), "bb-tunnel-conn");
                        h.setDaemon(true);
                        h.start();
                    } catch (Throwable e) {
                        break;
                    }
                }
            }, "bb-net-tunnel");
            t.setDaemon(true);
            t.start();
            sStarted = true;
            CrashFileReporter.note("[PROXY] tunnel up 127.0.0.1:" + port);
        } catch (Throwable e) {
            CrashFileReporter.note("[PROXY] start fail: " + e);
        }
    }

    private static void handle(Socket client) {
        String first = "?";
        try {
            client.setSoTimeout(30000);
            BufferedReader br = new BufferedReader(new InputStreamReader(client.getInputStream(), "ISO-8859-1"));
            first = br.readLine();
            if (first == null) {
                client.close();
                return;
            }
            StringBuilder headers = new StringBuilder();
            String line;
            while ((line = br.readLine()) != null && !line.isEmpty()) {
                headers.append(line).append("\r\n");
            }
            String host = null;
            int port = 80;
            boolean connect = first.startsWith("CONNECT");
            if (connect) {
                String hp = first.split(" ")[1];
                int i = hp.lastIndexOf(':');
                host = hp.substring(0, i);
                port = Integer.parseInt(hp.substring(i + 1));
            } else {
                // GET http://host/path HTTP/1.1 形式
                String url = first.split(" ")[1];
                if (url.startsWith("http://")) {
                    String rest = url.substring(7);
                    int i = rest.indexOf('/');
                    String hp = i >= 0 ? rest.substring(0, i) : rest;
                    int j = hp.lastIndexOf(':');
                    host = j >= 0 ? hp.substring(0, j) : hp;
                    port = j >= 0 ? Integer.parseInt(hp.substring(j + 1)) : 80;
                }
            }
            if (host == null) {
                CrashFileReporter.note("[PROXY] unparsed: " + first);
                client.close();
                return;
            }
            Socket up = new Socket();
            up.connect(new InetSocketAddress(host, port), 10000);
            up.setSoTimeout(30000);
            OutputStream out = client.getOutputStream();
            if (connect) {
                out.write("HTTP/1.1 200 Connection Established\r\n\r\n".getBytes("ISO-8859-1"));
                out.flush();
            } else {
                OutputStream uo = up.getOutputStream();
                uo.write((first + "\r\n" + headers + "\r\n").getBytes("ISO-8859-1"));
                uo.flush();
            }
            CrashFileReporter.note("[PROXY] " + first + " -> ok");
            pipe(client, up);
            pipe(up, client);
        } catch (Throwable e) {
            CrashFileReporter.note("[PROXY] " + first + " -> EX " + e);
            try {
                client.close();
            } catch (Throwable ignored) {
            }
        }
    }

    private static void pipe(Socket from, Socket to) {
        Thread t = new Thread(() -> {
            try {
                InputStream in = from.getInputStream();
                OutputStream out = to.getOutputStream();
                byte[] buf = new byte[65536];
                int n;
                while ((n = in.read(buf)) > 0) {
                    out.write(buf, 0, n);
                    out.flush();
                }
            } catch (Throwable ignored) {
            } finally {
                try {
                    to.shutdownOutput();
                } catch (Throwable ignored) {
                }
            }
        }, "bb-tunnel-pipe");
        t.setDaemon(true);
        t.start();
    }
}

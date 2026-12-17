package top.niunaijun.blackbox.fake.service;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.os.Build;
import android.webkit.WebView;
import android.webkit.WebViewDatabase;
import android.webkit.WebSettings;

import java.io.File;
import java.lang.reflect.Method;

import top.niunaijun.blackbox.BlackBoxCore;
import top.niunaijun.blackbox.fake.hook.ClassInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.utils.Slog;
import top.niunaijun.blackbox.app.BActivityThread;


public class WebViewProxy extends ClassInvocationStub {
    public static final String TAG = "WebViewProxy";

    public WebViewProxy() {
        super();
    }

    
    @Override
    protected Object getWho() {
        return null; 
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        
    }

    @Override
    public boolean isBadEnv() {
        return false;
    }

    
    @ProxyMethod("<init>")
    public static class Constructor extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            Slog.d(TAG, "WebView: Constructor called, intercepting to prevent data directory conflicts");
            Context context = null;
            try {
                if (args != null && args.length > 0 && args[0] instanceof Context) {
                    context = (Context) args[0];
                } else {
                    context = BlackBoxCore.getContext();
                }

                if (context != null) {
                    
                    // 目录劫持已移除：PID 后缀目录导致缓存每次重启换家 => net::ERR_CACHE_MISS。
                    // 多进程冲突改由启动时 setDataDirectorySuffix(稳定后缀) 解决。
                    Slog.d(TAG, "WebView: Constructor (no dir hijack)");
                }

                
                Object result = method.invoke(who, args);

                if (result instanceof WebView) {
                    WebView webView = (WebView) result;
                    
                    configureWebView(webView);
                }

                return result;
            } catch (Exception e) {
                Slog.w(TAG, "WebView: Constructor failed, attempting fallback", e);
                
                return createFallbackWebView(context);
            }
        }
        
        private void configureWebView(WebView webView) {
            try {
                WebSettings settings = webView.getSettings();
                if (settings != null) {
                    
                    settings.setJavaScriptEnabled(true);
                    
                    settings.setDomStorageEnabled(true);
                    
                    settings.setDatabaseEnabled(true);
                    
                    settings.setCacheMode(WebSettings.LOAD_DEFAULT);

                    
                    try {
                        
                        Method setAppCacheEnabled = settings.getClass().getMethod("setAppCacheEnabled", boolean.class);
                        setAppCacheEnabled.invoke(settings, true);

                        if (webView.getContext() != null) {
                            Method setAppCachePath = settings.getClass().getMethod("setAppCachePath", String.class);
                            setAppCachePath.invoke(settings, webView.getContext().getCacheDir().getAbsolutePath());
                        }
                    } catch (Throwable e) {
                        
                        Slog.w(TAG, "WebView: AppCache not supported: " + e.getMessage());
                    }

                    
                    settings.setBlockNetworkLoads(false);
                    settings.setBlockNetworkImage(false);

                    
                    settings.setAllowFileAccess(true);
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.JELLY_BEAN) {
                        settings.setAllowFileAccessFromFileURLs(true);
                        settings.setAllowUniversalAccessFromFileURLs(true);
                    }

                    
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                        settings.setMixedContentMode(WebSettings.MIXED_CONTENT_ALWAYS_ALLOW);
                    }

                    
                    String userAgent = settings.getUserAgentString();
                    if (userAgent != null && !userAgent.contains("BlackBox")) {
                        /* UA 保持原样，不追加容器标识 */
                    }

                    
                    try {
                        webView.setNetworkAvailable(true);
                    } catch (Exception e) {
                        
                    }

                    
                    settings.setAllowContentAccess(true);

                    
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                         settings.setSafeBrowsingEnabled(false);
                    }

                    Slog.d(TAG, "WebView: Configured successfully with network access enabled");
                }
            } catch (Exception e) {
                Slog.w(TAG, "WebView: Failed to configure settings", e);
            }
        }
        
        private WebView createFallbackWebView(Context context) {
            try {
                if (context != null) {
                    WebView webView = new WebView(context);
                    WebSettings settings = webView.getSettings();
                    if (settings != null) {
                        settings.setJavaScriptEnabled(true);
                        settings.setDomStorageEnabled(true);
                    }
                    Slog.d(TAG, "WebView: Created fallback WebView");
                    return webView;
                }
            } catch (Exception e) {
                Slog.e(TAG, "WebView: Failed to create fallback WebView", e);
            }
            return null;
        }
    }

    @ProxyMethod("setDataDirectorySuffix")
    public static class SetDataDirectorySuffix extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            // 原样透传：PID 后缀会让缓存目录每次重启变化 => ERR_CACHE_MISS
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("getDataDirectory")
    public static class GetDataDirectory extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            // 原样透传，浏览器进程/网络服务进程/重启后都指向同一缓存目录
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("getInstance")
    public static class GetWebViewDatabaseInstance extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            // 数据库路径劫持已移除（假属性无人读取且 PID 后缀制造不一致）
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("loadUrl")
    public static class LoadUrl extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (args != null && args.length > 0) {
                String url = (String) args[0];
                Slog.d(TAG, "WebView: loadUrl called with: " + url);
            }
            return method.invoke(who, args);
        }
    }
}

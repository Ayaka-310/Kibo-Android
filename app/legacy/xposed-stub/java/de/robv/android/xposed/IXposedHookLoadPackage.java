package de.robv.android.xposed;

/** compileOnly stub：真实实现由 LSPosed 在运行期提供。 */
public interface IXposedHookLoadPackage {
    void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable;
}

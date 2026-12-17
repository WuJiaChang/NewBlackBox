package top.niunaijun.blackboxa.view.fake


import android.app.Activity
import android.os.Bundle
import android.view.inputmethod.InputMethodManager
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.preference.PreferenceManager
import com.afollestad.materialdialogs.MaterialDialog
import com.afollestad.materialdialogs.input.input
import org.osmdroid.config.Configuration
import org.osmdroid.events.MapEventsReceiver
import org.osmdroid.tileprovider.tilesource.OnlineTileSourceBase
import org.osmdroid.tileprovider.tilesource.TileSourcePolicy
import org.osmdroid.util.GeoPoint
import org.osmdroid.util.MapTileIndex
import org.osmdroid.views.overlay.MapEventsOverlay
import org.osmdroid.views.overlay.Marker
import top.niunaijun.blackbox.entity.location.BLocation
import top.niunaijun.blackboxa.databinding.ActivityOsmdroidBinding
import top.niunaijun.blackboxa.util.inflate
import top.niunaijun.blackboxa.util.toast


/**
 * 高德在线瓦片（国内可达，免 key 的公开瓦片端点）。
 * OSM MAPNIK 的 tile.openstreetmap.org 在国内基本拿不到 → 页面显示灰格子。
 * 另备腾讯地图瓦片做第二选择（若高德端点被限）。
 */
object AmapTileSource : OnlineTileSourceBase(
    "AMapVector", 3, 18, 256, ".png",
    arrayOf("https://webrd0{s}.is.autonavi.com/appmaptile?lang=zh_cn&size=1&scale=1&style=8&x={x}&y={y}&z={z}"),
    "© AutoNavi", TileSourcePolicy(2, TileSourcePolicy.FLAG_USER_AGENT_MEANINGFUL)
) {
    override fun getTileURLString(pMapTileIndex: Long): String {
        // {s} 子域轮转 1..4（getBaseUrl 会给数组里的条目；这里自己拼）
        val sub = ((pMapTileIndex % 4) + 1).toString()
        return "https://webrd0$sub.is.autonavi.com/appmaptile?lang=zh_cn&size=1&scale=1&style=8&x=" +
                MapTileIndex.getX(pMapTileIndex) + "&y=" + MapTileIndex.getY(pMapTileIndex) +
                "&z=" + MapTileIndex.getZoom(pMapTileIndex)
    }
}


class FollowMyLocationOverlay : AppCompatActivity() {
    val TAG: String = "FollowMyLocationOverlay"

    private val REQUEST_PERMISSIONS_REQUEST_CODE = 1

    private val binding: ActivityOsmdroidBinding by inflate()

    lateinit var startPoint: GeoPoint

    private lateinit var startMarker: Marker

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        // osmdroid：文件缓存放私有目录 + 合法 UserAgent（OSM/高德端点都会拒空 UA）
        try {
            val cfg = Configuration.getInstance()
            cfg.load(this, PreferenceManager.getDefaultSharedPreferences(this))
            cfg.userAgentValue = "BlackBox/" + packageName
            val base = getExternalFilesDir(null) ?: filesDir
            cfg.osmdroidBasePath = base
            cfg.osmdroidTileCache = java.io.File(base, "osmdroid")
        } catch (_: Throwable) {
        }

        setContentView(binding.root)

        val location: BLocation? = intent.getParcelableExtra("location")

        startPoint = if (location == null) {
            GeoPoint(30.2736, 120.1563)
        } else {
            GeoPoint(location.latitude, location.longitude)
        }


        startMarker = Marker(binding.map)
        startMarker.position = startPoint
        startMarker.setAnchor(Marker.ANCHOR_CENTER, Marker.ANCHOR_BOTTOM)

        binding.map.overlays.add(startMarker)
        val mReceive: MapEventsReceiver = object : MapEventsReceiver {
            override fun singleTapConfirmedHelper(p: GeoPoint): Boolean {
                startPoint = p
                startMarker.position = p
                startMarker.setAnchor(Marker.ANCHOR_CENTER, Marker.ANCHOR_BOTTOM)
                // 之前这里重复 add 且从不 invalidate() → 选点后画面不动 = “没法选点”
                binding.map.invalidate()
                toast(p.latitude.toString() + " - " + p.longitude.toString())
                return true
            }

            override fun longPressHelper(p: GeoPoint): Boolean {
                return false
            }
        }
        binding.map.overlays.add(MapEventsOverlay(mReceive))
        val mapController = binding.map.controller
        mapController.setZoom(12.5)

        mapController.setCenter(startPoint)
        // 高德瓦片替代 OSM MAPNIK（国内灰格子）
        binding.map.setTileSource(AmapTileSource)
        binding.map.setMultiTouchControls(true)
        binding.map.invalidate()

        // 手动输入经纬度兜底：瓦片全挂也能选点保存
        binding.btnManual.setOnClickListener { showManualInput() }
    }

    private fun showManualInput() {
        try {
            MaterialDialog(this).show {
                title(text = getString(top.niunaijun.blackboxa.R.string.manual_lat_lng))
                message(text = "纬度,经度（英文逗号分隔，如 30.2736,120.1563）")
                input(hint = "30.2736,120.1563") { _, text ->
                    try {
                        val parts = text.toString().trim().split(",")
                        if (parts.size != 2) {
                            toast("格式：纬度,经度")
                            return@input
                        }
                        val lat = parts[0].trim().toDouble()
                        val lng = parts[1].trim().toDouble()
                        if (lat < -90 || lat > 90 || lng < -180 || lng > 180) {
                            toast("经纬度超出范围")
                            return@input
                        }
                        startPoint = GeoPoint(lat, lng)
                        startMarker.position = startPoint
                        binding.map.controller.setCenter(startPoint)
                        binding.map.invalidate()
                        toast("已定位到 $lat , $lng")
                    } catch (t: Throwable) {
                        toast("格式错误：$t")
                    }
                }
                positiveButton(text = "跳转") { }
                negativeButton(text = "取消")
            }
        } catch (t: Throwable) {
            toast("输入框异常：$t")
        }
    }

    override fun onBackPressed() {
        finishWithResult(startPoint)
    }

    override fun onResume() {
        super.onResume()
        binding.map.onResume() 
    }

    override fun onPause() {
        super.onPause()
        binding.map.onPause()  
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray
    ) {
        val permissionsToRequest = ArrayList<String>()
        var i = 0
        while (i < grantResults.size) {
            permissionsToRequest.add(permissions[i])
            i++
        }
        if (permissionsToRequest.size > 0) {
            ActivityCompat.requestPermissions(
                this,
                permissionsToRequest.toTypedArray(),
                REQUEST_PERMISSIONS_REQUEST_CODE
            )
        }
    }

    private fun finishWithResult(geoPoint: GeoPoint) {
        intent.putExtra("latitude", geoPoint.latitude)
        intent.putExtra("longitude", geoPoint.longitude)
        setResult(Activity.RESULT_OK, intent)
        val imm: InputMethodManager = getSystemService(INPUT_METHOD_SERVICE) as InputMethodManager
        window.peekDecorView()?.run {
            imm.hideSoftInputFromWindow(windowToken, 0)
        }
        finish()
    }

}

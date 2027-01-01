package org.n2t.android

import android.app.Activity
import android.content.pm.PackageManager
import android.graphics.Color
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.ToggleButton
import androidx.core.graphics.ColorUtils
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import com.google.zxing.client.android.R as ZxingR
import com.journeyapps.barcodescanner.CaptureActivity
import com.journeyapps.barcodescanner.DecoratedBarcodeView

class PairCaptureActivity : CaptureActivity() {
    companion object {
        const val RESULT_PASTE_URI = Activity.RESULT_FIRST_USER
    }

    override fun onCreate(state: Bundle?) {
        window.addFlags(WindowManager.LayoutParams.FLAG_SECURE)
        super.onCreate(state)
    }

    override fun initializeContent(): DecoratedBarcodeView {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        val ui = N2tTheme(this)
        val screen = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(ui.bg)
            ViewCompat.setOnApplyWindowInsetsListener(this) { view, insets ->
                val safe = insets.getInsets(WindowInsetsCompat.Type.systemBars() or
                    WindowInsetsCompat.Type.displayCutout())
                view.setPadding(safe.left, safe.top, safe.right, safe.bottom)
                insets
            }
        }
        val header = LinearLayout(this).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(ui.dp(8), ui.dp(4), ui.dp(8), ui.dp(4))
        }
        screen.addView(header, MATCH_PARENT, WRAP_CONTENT)
        layoutInflater.inflate(ZxingR.layout.zxing_capture, screen)
        val scanner = screen.findViewById<DecoratedBarcodeView>(ZxingR.id.zxing_barcode_scanner)
        scanner.layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, 0, 1f)
        scanner.statusView.visibility = View.GONE
        scanner.viewFinder.setLaserVisibility(false)
        scanner.viewFinder.setMaskColor(ColorUtils.setAlphaComponent(ui.bg, 160))
        val frame = ui.box(Color.TRANSPARENT, ui.rose).apply { setStroke(ui.dp(2), ui.rose) }
        scanner.viewFinder.overlay.add(frame)
        scanner.barcodeView.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            scanner.barcodeView.framingRect?.let { frame.bounds = it }
        }

        val target = ui.dp(48)
        header.addView(ui.barIcon(R.drawable.ic_close, "Close") { finish() }.apply {
            background = ui.interactive(Color.TRANSPARENT, Color.TRANSPARENT, 24)
            isFocusable = true
        }, target, target)
        header.addView(ui.label("Scan pairing QR", 17f, ui.strong, bold = true).apply {
            gravity = Gravity.CENTER
            isAccessibilityHeading = true
        }, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
        if (packageManager.hasSystemFeature(PackageManager.FEATURE_CAMERA_FLASH)) {
            val torch = ToggleButton(this).apply {
                id = android.R.id.toggle
                textOn = ""
                textOff = ""
                ui.button("", compact = true, button = this)
                background = ui.interactive(Color.TRANSPARENT, Color.TRANSPARENT, 24)
                foreground = getDrawable(R.drawable.ic_torch)
                foregroundGravity = Gravity.CENTER
                foregroundTintList = textColors
                contentDescription = "Torch"
                tooltipText = contentDescription
                ViewCompat.setStateDescription(this, "Off")
                setOnCheckedChangeListener { button, checked ->
                    ViewCompat.setStateDescription(button, if (checked) "On" else "Off")
                }
                onTap { if (isChecked) scanner.setTorchOn() else scanner.setTorchOff() }
            }
            header.addView(torch, target, target)
            scanner.setTorchListener(object : DecoratedBarcodeView.TorchListener {
                override fun onTorchOn() { torch.isChecked = true }
                override fun onTorchOff() { torch.isChecked = false }
            })
        } else header.addView(View(this), target, target)

        screen.addView(ui.button("Paste URI", N2tTheme.Role.TONAL).apply {
            onTap {
                setResult(RESULT_PASTE_URI)
                finish()
            }
        }, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply {
            val margin = ui.dp(16)
            setMargins(margin, margin, margin, margin)
        })
        setContentView(screen)
        return scanner
    }
}

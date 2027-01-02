package org.n2t.android

import android.animation.ValueAnimator
import android.app.Dialog
import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Insets
import android.graphics.Path
import android.graphics.Typeface
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.InsetDrawable
import android.graphics.drawable.LayerDrawable
import android.graphics.drawable.ShapeDrawable
import android.graphics.drawable.StateListDrawable
import android.graphics.drawable.shapes.PathShape
import android.os.Build
import android.text.TextUtils
import android.transition.ChangeBounds
import android.transition.Fade
import android.transition.TransitionManager
import android.transition.TransitionSet
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.RoundedCorner
import android.view.View
import android.view.ViewTreeObserver
import android.view.WindowInsets as PlatformWindowInsets
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.Button
import android.widget.FrameLayout
import android.widget.ImageButton
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.TextView
import android.widget.ToggleButton
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.systemBars
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.Text
import androidx.compose.material3.Typography
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color as ComposeColor
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.colorResource
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.graphics.PathParser
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.accessibility.AccessibilityNodeInfoCompat.AccessibilityActionCompat
import kotlin.math.ceil
import kotlin.math.roundToInt
import kotlin.math.sqrt

private val N2tTypography = Typography(
    headlineLarge = TextStyle(fontSize = 32.sp, lineHeight = 40.sp,
        fontWeight = FontWeight.SemiBold, letterSpacing = (-0.8).sp),
    headlineMedium = TextStyle(fontSize = 28.sp, lineHeight = 36.sp,
        fontWeight = FontWeight.SemiBold, letterSpacing = (-0.6).sp),
    headlineSmall = TextStyle(fontSize = 24.sp, lineHeight = 32.sp,
        fontWeight = FontWeight.SemiBold, letterSpacing = (-0.5).sp),
    titleLarge = TextStyle(fontSize = 20.sp, lineHeight = 26.sp,
        fontWeight = FontWeight.SemiBold, letterSpacing = (-0.4).sp),
    titleMedium = TextStyle(fontSize = 16.sp, lineHeight = 22.sp,
        fontWeight = FontWeight.Medium, letterSpacing = (-0.2).sp),
    titleSmall = TextStyle(fontSize = 14.sp, lineHeight = 20.sp,
        fontWeight = FontWeight.Medium, letterSpacing = (-0.1).sp),
    bodyLarge = TextStyle(fontSize = 16.sp, lineHeight = 24.sp),
    bodyMedium = TextStyle(fontSize = 15.sp, lineHeight = 22.sp),
    bodySmall = TextStyle(fontSize = 13.sp, lineHeight = 18.sp),
    labelLarge = TextStyle(fontSize = 14.sp, lineHeight = 20.sp, fontWeight = FontWeight.Medium),
    labelMedium = TextStyle(fontSize = 12.sp, lineHeight = 16.sp, fontWeight = FontWeight.Medium),
    labelSmall = TextStyle(fontSize = 12.sp, lineHeight = 16.sp, fontWeight = FontWeight.Medium,
        fontFamily = FontFamily.Monospace, letterSpacing = 1.sp)
)

private val N2tShapes = Shapes(
    small = RoundedCornerShape(10.dp),
    medium = RoundedCornerShape(14.dp),
    large = RoundedCornerShape(20.dp)
)

@Composable
internal fun roundedCornerInsets(): WindowInsets {
    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return WindowInsets(0, 0, 0, 0)
    val view = LocalView.current
    val corners = remember(view) { mutableStateOf(roundedCornerClearance(view.rootWindowInsets)) }
    DisposableEffect(view) {
        // Observe root inset changes without replacing Compose's inset listener.
        val observer = view.viewTreeObserver
        var lastInsets = view.rootWindowInsets
        val listener = ViewTreeObserver.OnPreDrawListener {
            val current = view.rootWindowInsets
            if (current != lastInsets) {
                lastInsets = current
                corners.value = roundedCornerClearance(current)
            }
            true
        }
        corners.value = roundedCornerClearance(lastInsets)
        observer.addOnPreDrawListener(listener)
        onDispose {
            (if (observer.isAlive) observer else view.viewTreeObserver).removeOnPreDrawListener(listener)
        }
    }
    val inset = corners.value
    return WindowInsets(inset.left, inset.top, inset.right, inset.bottom)
}

@androidx.annotation.RequiresApi(Build.VERSION_CODES.S)
private fun roundedCornerClearance(insets: PlatformWindowInsets?): Insets {
    fun clearance(position: Int): Int {
        val radius = insets?.getRoundedCorner(position)?.radius ?: 0
        return ceil(radius * (1 - 1 / sqrt(2.0))).toInt()
    }
    val topLeft = clearance(RoundedCorner.POSITION_TOP_LEFT)
    val topRight = clearance(RoundedCorner.POSITION_TOP_RIGHT)
    val bottomLeft = clearance(RoundedCorner.POSITION_BOTTOM_LEFT)
    val bottomRight = clearance(RoundedCorner.POSITION_BOTTOM_RIGHT)
    return Insets.of(
        maxOf(topLeft, bottomLeft),
        maxOf(topLeft, topRight),
        maxOf(topRight, bottomRight),
        maxOf(bottomLeft, bottomRight),
    )
}

@Composable
internal fun Modifier.usableScreenPadding(): Modifier =
    windowInsetsPadding(WindowInsets.safeDrawing.union(roundedCornerInsets()))

@Composable
internal fun usableSystemAndCornerInsets(): WindowInsets =
    WindowInsets.systemBars.union(WindowInsets.displayCutout).union(roundedCornerInsets())

@Composable
internal fun DarkMirrorTheme(content: @Composable () -> Unit) {
    val context = LocalContext.current
    val colors = remember(context) {
        with(N2tTheme(context)) {
            darkColorScheme(
                primary = ComposeColor(rose), onPrimary = ComposeColor(bg),
                primaryContainer = ComposeColor(tonal), onPrimaryContainer = ComposeColor(rose),
                secondary = ComposeColor(slate), onSecondary = ComposeColor(bg),
                secondaryContainer = ComposeColor(tonal), onSecondaryContainer = ComposeColor(rose),
                tertiary = ComposeColor(slate), onTertiary = ComposeColor(bg),
                tertiaryContainer = ComposeColor(raised), onTertiaryContainer = ComposeColor(slate),
                background = ComposeColor(bg), onBackground = ComposeColor(strong),
                surface = ComposeColor(surface), onSurface = ComposeColor(strong),
                surfaceVariant = ComposeColor(raised), onSurfaceVariant = ComposeColor(text),
                surfaceDim = ComposeColor(canvas), surfaceBright = ComposeColor(raised),
                surfaceContainerLowest = ComposeColor(bg), surfaceContainerLow = ComposeColor(canvas),
                surfaceContainer = ComposeColor(surface), surfaceContainerHigh = ComposeColor(raised),
                surfaceContainerHighest = ComposeColor(raised),
                outline = ComposeColor(muted), outlineVariant = ComposeColor(borderStrong),
                error = ComposeColor(destructive), onError = ComposeColor(bg),
                errorContainer = ComposeColor(destructiveSurface), onErrorContainer = ComposeColor(destructive),
                inverseSurface = ComposeColor(strong), inverseOnSurface = ComposeColor(bg),
                inversePrimary = ComposeColor(tonal)
            )
        }
    }
    MaterialTheme(colorScheme = colors, typography = N2tTypography, shapes = N2tShapes, content = content)
}

@Composable
internal fun N2tHairline(modifier: Modifier = Modifier) {
    HorizontalDivider(modifier, thickness = 0.5.dp, color = colorResource(R.color.n2t_border))
}

@Composable
internal fun N2tHorizonRule(modifier: Modifier = Modifier) {
    val slate = MaterialTheme.colorScheme.secondary.copy(alpha = 0.2f)
    val rose = MaterialTheme.colorScheme.primary.copy(alpha = 0.6f)
    Spacer(modifier.fillMaxWidth().height(1.dp).background(Brush.horizontalGradient(
        0f to ComposeColor.Transparent, 0.32f to slate, 0.5f to rose, 0.68f to slate, 1f to ComposeColor.Transparent
    )))
}

@Composable
internal fun N2tEyebrow(text: String, modifier: Modifier = Modifier) {
    Text(text.uppercase(), modifier.semantics { heading() }, color = colorResource(R.color.n2t_muted),
        style = MaterialTheme.typography.labelSmall)
}

internal fun View.onTap(action: () -> Unit) {
    setOnClickListener {
        performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
        action()
    }
}

internal fun fitsRow(available: Int, count: Int, target: Int, gap: Int) =
    available >= count * target + (count - 1) * gap

// Drop shortcuts in pairs so the handle stays centered.
internal fun navigationSlots(width: Int, widest: Int, minimum: Int, gap: Int) = when {
    fitsRow(width, 5, maxOf(widest, minimum), gap) -> 5
    fitsRow(width, 3, minimum, gap) -> 3
    else -> 1
}

internal fun LinearLayout.widestChild() = (0 until childCount).maxOf {
    getChildAt(it).apply { measure(0, 0) }.measuredWidth
}

internal class N2tTheme(private val context: Context) {
    companion object {
        const val TITLE = 24f
        const val HEADING = 20f
        const val BODY = 16f
        const val LABEL = 14f
        const val CAPTION = 12f
        private const val MOTION_MS = 200L

        // Shared, read-only Bevel Cut geometry from site/assets/logo.svg.
        const val MARK_WIDTH = 240
        const val MARK_HEIGHT = 88
        val letters by lazy {
            requireNotNull(PathParser.createPathFromPathData("M12 76V22L22 12H62L72 22V76H54V28H30V76H12Z " +
                "M174 12H192V24H218V38H192V60H218V76H184L174 66V38H164V24H174V12Z"))
        }
        val two by lazy {
            requireNotNull(PathParser.createPathFromPathData(
                "M86 22L96 12H144L154 22V42L144 52H104V60H154V76H86V46L96 36H136V28H86V22Z"))
        }
    }

    enum class Role { PRIMARY, TONAL, SECONDARY, DESTRUCTIVE }

    val bg = context.getColor(R.color.n2t_bg)
    val canvas = context.getColor(R.color.n2t_canvas)
    val surface = context.getColor(R.color.n2t_surface)
    val raised = context.getColor(R.color.n2t_raised)
    val tonal = context.getColor(R.color.n2t_tonal)
    val destructive = context.getColor(R.color.n2t_destructive)
    val destructiveSurface = context.getColor(R.color.n2t_destructive_surface)
    val border = context.getColor(R.color.n2t_border)
    val borderStrong = context.getColor(R.color.n2t_border_strong)
    val strong = context.getColor(R.color.n2t_strong)
    val text = context.getColor(R.color.n2t_text)
    val muted = context.getColor(R.color.n2t_muted)
    val slate = context.getColor(R.color.n2t_slate)
    val rose = context.getColor(R.color.n2t_rose)

    fun dp(value: Int) = (value * context.resources.displayMetrics.density).roundToInt()

    fun spaceChildren(row: LinearLayout) {
        row.dividerDrawable = GradientDrawable().apply {
            setColor(Color.TRANSPARENT)
            setSize(dp(8), dp(8))
        }
        row.showDividers = LinearLayout.SHOW_DIVIDER_MIDDLE
    }

    fun box(fill: Int = surface, line: Int = border, radius: Int = 16) = GradientDrawable().apply {
        setColor(fill)
        setStroke(dp(1), line)
        cornerRadius = dp(radius).toFloat()
    }

    private val checked = intArrayOf(android.R.attr.state_checked)
    private val disabled = intArrayOf(-android.R.attr.state_enabled)
    private val normal = intArrayOf()

    fun interactive(fill: Int = surface, line: Int = border, radius: Int = 16) = StateListDrawable().apply {
        val pressed = android.R.attr.state_pressed
        val focused = android.R.attr.state_focused
        val accent = if (fill == destructiveSurface) destructive else rose
        addState(disabled, box(canvas, border, radius))
        addState(checked + pressed, box(slate, strong, radius))
        addState(checked + focused, box(rose, strong, radius))
        addState(checked, box(rose, rose, radius))
        addState(intArrayOf(pressed), box(if (fill == rose) slate else bg, accent, radius))
        addState(intArrayOf(focused), box(fill, if (fill == rose) strong else accent, radius))
        addState(intArrayOf(android.R.attr.state_selected), box(fill, accent, radius))
        addState(normal, box(fill, line, radius))
    }

    fun label(value: String, size: Float = BODY, color: Int = text, bold: Boolean = false) =
        TextView(context).apply {
            text = value
            textSize = size
            setTextColor(color)
            if (bold) typeface = Typeface.DEFAULT_BOLD
        }

    fun button(value: String, primary: Boolean = false, compact: Boolean = false,
               color: Int = if (primary) bg else strong, button: Button = Button(context)) =
        button(value, if (primary) Role.PRIMARY else Role.SECONDARY, compact, color, button)

    fun button(value: String, role: Role, compact: Boolean = false, color: Int = when (role) {
        Role.PRIMARY -> bg
        Role.TONAL -> rose
        Role.SECONDARY -> strong
        Role.DESTRUCTIVE -> destructive
    }, button: Button = Button(context)): Button {
        val radius = if (compact) 24 else 12
        val face = when (role) {
            Role.PRIMARY -> interactive(rose, rose, 24)
            Role.TONAL -> interactive(tonal, tonal, radius)
            Role.SECONDARY -> interactive(surface, borderStrong, radius)
            Role.DESTRUCTIVE -> interactive(destructiveSurface, destructiveSurface, radius)
        }
        return button.styled(value, compact, color, face)
    }

    private fun Button.styled(value: String, compact: Boolean, color: Int, face: StateListDrawable) =
        apply {
            val inset = if (compact) dp(6) else 0
            text = value
            isAllCaps = false
            textSize = if (compact) LABEL else BODY
            setSingleLine(false)
            ellipsize = null
            gravity = Gravity.CENTER
            stateListAnimator = null
            backgroundTintList = null
            background = InsetDrawable(face, 0, inset, 0, inset)
            setTextColor(ColorStateList(arrayOf(disabled, checked, normal), intArrayOf(muted, bg, color)))
            minWidth = dp(48)
            minimumWidth = dp(48)
            minHeight = dp(48)
            minimumHeight = dp(48)
            val pad = dp(if (compact) 8 else 16)
            setPadding(pad, dp(8), pad, dp(8))
        }

    fun actionRow(title: String, icon: Int, role: Role = Role.SECONDARY) = actionRow(title, icon, when (role) {
        Role.PRIMARY, Role.TONAL -> rose
        Role.SECONDARY -> strong
        Role.DESTRUCTIVE -> destructive
    })

    private fun actionRow(title: String, icon: Int, color: Int) =
        Button(context).styled(title, false, color, interactive(Color.TRANSPARENT, Color.TRANSPARENT, 0)).apply {
            minHeight = dp(56)
            minimumHeight = dp(56)
            gravity = Gravity.START or Gravity.CENTER_VERTICAL
            letterSpacing = 0f
            setPadding(0, dp(8), 0, dp(8))
            setCompoundDrawablesRelativeWithIntrinsicBounds(icon, 0, 0, 0)
            compoundDrawableTintList = textColors
            compoundDrawablePadding = dp(16)
        }

    fun barButton(value: String, description: String = value, click: () -> Unit) =
        button(value, compact = true).apply {
            contentDescription = description
            isFocusable = false
            if (value.length == 1) textSize = HEADING
            setPadding(dp(6), dp(6), dp(6), dp(6))
            onTap(click)
        }

    fun barIcon(icon: Int, description: String, click: () -> Unit) = ImageButton(context).apply {
        setImageResource(icon)
        contentDescription = description
        tooltipText = description
        background = InsetDrawable(interactive(surface, borderStrong, 24), 0, dp(6), 0, dp(6))
        setPadding(0, 0, 0, 0)
        minimumWidth = dp(48)
        minimumHeight = dp(48)
        isFocusable = false
        onTap(click)
    }

    fun barToggle(value: String, change: (Boolean) -> Unit) = ToggleButton(context).apply {
        textOn = "$value ✓"
        textOff = value
        isSaveEnabled = false
        isFocusable = false
        button(value, compact = true, button = this)
        contentDescription = "Control modifier"
        setPadding(dp(6), dp(8), dp(6), dp(8))
        minWidth = maxOf(dp(48), paint.measureText(textOn.toString()).roundToInt() + dp(14))
        setOnCheckedChangeListener { _, checked -> change(checked) }
        onTap {}
    }

    fun fab(value: String, click: () -> Unit) = button(value, primary = true).apply {
        elevation = dp(6).toFloat()
        val pad = dp(24)
        setPadding(pad, 0, pad, 0)
        onTap(click)
    }

    inner class Sheet(title: String) : Dialog(context, android.R.style.Theme_Material_Dialog_NoActionBar) {
        private fun column() = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            dividerDrawable = GradientDrawable().apply {
                setColor(border)
                setSize(dp(1), dp(1))
            }
            showDividers = LinearLayout.SHOW_DIVIDER_MIDDLE
        }

        private var rows = column()
        private val panel = object : LinearLayout(context) {
            override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
                val width = minOf(MeasureSpec.getSize(widthMeasureSpec), dp(640))
                super.onMeasure(MeasureSpec.makeMeasureSpec(width, MeasureSpec.EXACTLY), heightMeasureSpec)
            }
        }

        init {
            setCanceledOnTouchOutside(true)
            window!!.apply {
                WindowCompat.setDecorFitsSystemWindows(this, false)
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                setGravity(Gravity.BOTTOM)
                setLayout(MATCH_PARENT, WRAP_CONTENT)
                setWindowAnimations(0)
            }
            panel.apply {
                orientation = LinearLayout.VERTICAL
                background = box(raised, Color.TRANSPARENT, 20)
                setPadding(dp(16), dp(8), dp(16), dp(16))
                // Keep taps between rows from reaching the dismissible margin.
                isClickable = true
                importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
                addView(LinearLayout(context).apply {
                    gravity = Gravity.CENTER_VERTICAL
                    spaceChildren(this)
                    setPadding(0, 0, 0, dp(8))
                    addView(label(title, HEADING, strong, bold = true).apply {
                        isAccessibilityHeading = true
                        maxLines = 2
                        ellipsize = TextUtils.TruncateAt.END
                    }, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
                    addView(barIcon(R.drawable.ic_close, "Close") { cancel() }.apply {
                        background = interactive(Color.TRANSPARENT, Color.TRANSPARENT, 24)
                        isFocusable = true
                    })
                }, MATCH_PARENT, WRAP_CONTENT)
                addView(ScrollView(context).apply {
                    addView(rows, MATCH_PARENT, WRAP_CONTENT)
                }, MATCH_PARENT, WRAP_CONTENT)
            }
            setContentView(FrameLayout(context).apply {
                setOnClickListener { cancel() }
                importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
                ViewCompat.setOnApplyWindowInsetsListener(this) { view, insets ->
                    val safe = insets.getInsets(WindowInsetsCompat.Type.systemBars() or
                        WindowInsetsCompat.Type.displayCutout() or WindowInsetsCompat.Type.ime())
                    view.setPadding(safe.left + dp(8), safe.top + dp(24),
                        safe.right + dp(8), safe.bottom + dp(8))
                    insets
                }
                addView(panel, FrameLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL))
            })
        }

        override fun onStart() {
            super.onStart()
            if (ValueAnimator.areAnimatorsEnabled()) {
                panel.translationY = dp(24).toFloat()
                panel.alpha = 0f
                panel.animate().translationY(0f).alpha(1f).setDuration(MOTION_MS).start()
            }
        }

        fun section(title: String) {
            content(label(title, LABEL, rose, bold = true).apply {
                isAccessibilityHeading = true
                setPadding(0, dp(16), 0, 0)
            })
        }

        fun content(view: View) {
            rows.addView(view, MATCH_PARENT, WRAP_CONTENT)
        }

        fun item(title: String, color: Int = text, close: Boolean = true, click: () -> Unit) {
            addAction(actionRow(title, 0, color = color), close, click)
        }

        fun action(title: String, icon: Int, role: Role = Role.SECONDARY, close: Boolean = true,
                   click: () -> Unit) {
            addAction(actionRow(title, icon, role), close, click)
        }

        private fun addAction(row: Button, close: Boolean, click: () -> Unit) {
            row.onTap {
                if (isShowing) {
                    if (close) dismiss()
                    click()
                }
            }
            content(row)
        }

        fun group(title: String, icon: Int = 0, expanded: Boolean = false, build: Sheet.() -> Unit) {
            val header = actionRow(title, icon, Role.TONAL).apply { isAccessibilityHeading = true }
            val body = column()
            content(header)
            content(body)
            val parent = rows
            rows = body
            try {
                build()
            } finally {
                rows = parent
            }

            fun showBody(open: Boolean) {
                body.visibility = if (open) View.VISIBLE else View.GONE
                header.setCompoundDrawablesRelativeWithIntrinsicBounds(icon, 0,
                    if (open) R.drawable.ic_up else R.drawable.ic_down, 0)
                ViewCompat.setStateDescription(header, if (open) "Expanded" else "Collapsed")
                val expand = AccessibilityActionCompat.ACTION_EXPAND
                val collapse = AccessibilityActionCompat.ACTION_COLLAPSE
                ViewCompat.removeAccessibilityAction(header, (if (open) expand else collapse).id)
                ViewCompat.replaceAccessibilityAction(header, if (open) collapse else expand, null) { view, _ ->
                    view.performClick()
                }
            }
            header.onTap {
                if (ValueAnimator.areAnimatorsEnabled()) {
                    val transition = TransitionSet().addTransition(ChangeBounds()).addTransition(Fade())
                    TransitionManager.beginDelayedTransition(parent, transition.setDuration(MOTION_MS))
                }
                showBody(body.visibility != View.VISIBLE)
            }
            showBody(expanded)
        }

        fun segments(title: String, options: List<String>, selected: Int, change: (Int) -> Unit) {
            content(label(title, LABEL, muted, bold = true).apply {
                setPadding(0, dp(8), 0, 0)
            })
            val group = object : RadioGroup(context) {
                override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
                    val width = MeasureSpec.getSize(widthMeasureSpec)
                    val inline = fitsRow(width, childCount, widestChild(), dp(8))
                    orientation = if (inline) HORIZONTAL else VERTICAL
                    for (i in 0 until childCount) {
                        val params = getChildAt(i).layoutParams as RadioGroup.LayoutParams
                        params.width = if (inline) 0 else MATCH_PARENT
                        params.weight = if (inline) 1f else 0f
                    }
                    super.onMeasure(widthMeasureSpec, heightMeasureSpec)
                }
            }
            spaceChildren(group)
            options.forEachIndexed { index, value ->
                val choice = RadioButton(context).apply {
                    id = View.generateViewId()
                    buttonDrawable = null
                    isChecked = index == selected
                }
                button(value, compact = true, button = choice).apply {
                    setPadding(dp(4), dp(8), dp(4), dp(8))
                    contentDescription = "$title · $value"
                    onTap { if (isShowing) change(index) }
                }
                group.addView(choice, RadioGroup.LayoutParams(MATCH_PARENT, WRAP_CONTENT))
            }
            content(group)
        }
    }

    fun wordmark(): ImageView {
        fun shape(path: Path, color: Int) =
            ShapeDrawable(PathShape(path, MARK_WIDTH.toFloat(), MARK_HEIGHT.toFloat())).apply {
                paint.color = color
                intrinsicWidth = MARK_WIDTH
                intrinsicHeight = MARK_HEIGHT
            }
        return ImageView(context).apply {
            setImageDrawable(LayerDrawable(arrayOf(shape(letters, slate), shape(two, rose))))
            scaleType = ImageView.ScaleType.FIT_START
            contentDescription = "n2t"
        }
    }
}

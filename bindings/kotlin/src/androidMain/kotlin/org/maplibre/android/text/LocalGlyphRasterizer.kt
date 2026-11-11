package org.maplibre.android.text

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.Typeface

/** Draws CJK glyphs from Android system fonts for MapLibre Native. */
public class LocalGlyphRasterizer {
  private val bitmap = Bitmap.createBitmap(BitmapSize, BitmapSize, Bitmap.Config.ARGB_8888)
  private val paint =
    Paint().apply {
      isAntiAlias = true
      textSize = TextSize
    }
  private val canvas = Canvas(bitmap)
  private val textBounds = Rect()
  private val typefaceCache = mutableMapOf<String, Typeface>()
  private var glyphTop = 0f

  private fun setTypeface(fontFamily: String, bold: Boolean) {
    val key = (if (bold) "bold:" else "regular:") + fontFamily
    paint.typeface =
      typefaceCache.getOrPut(key) {
        Typeface.create(fontFamily, if (bold) Typeface.BOLD else Typeface.NORMAL)
      }
  }

  protected fun drawGlyphBitmap(fontFamily: String, bold: Boolean, glyphId: Char): Bitmap {
    setTypeface(fontFamily, bold)
    val glyph = glyphId.toString()
    paint.getTextBounds(glyph, 0, glyph.length, textBounds)
    val glyphTopPixels = maxOf(0, -textBounds.top)
    glyphTop = glyphTopPixels / TextureScale - TopAdjustment
    canvas.drawColor(Color.WHITE)
    canvas.drawText(glyph, BaselineX, RasterBuffer + glyphTopPixels, paint)
    return bitmap
  }

  protected fun getLastGlyphTop(): Float = glyphTop

  private companion object {
    const val TextureScale = 2f
    const val BitmapSize = 60
    const val TextSize = 48f
    const val RasterBuffer = 6f
    const val TopAdjustment = 26.5f
    const val BaselineX = 10f
  }
}

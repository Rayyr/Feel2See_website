
import os
import json
import cv2
import numpy as np

from PIL import Image, ImageOps, ImageDraw, ImageFont


# ==================================================
# FEEL2SEE CONFIGURATION
# ==================================================

GRID_ROWS = 21
GRID_COLS = 21

TOTAL_RODS = GRID_ROWS * GRID_COLS

MAX_ROD_DISPLACEMENT_MM = 60.0

HEIGHT_LEVELS = 5

BACKGROUND_COLOR = (255, 255, 255)

OUTPUT_DIR = "output"


# ==================================================
# 1. EXIF ORIENTATION CORRECTION
# ==================================================

def correct_exif(image):
    """
    Correct image orientation using EXIF metadata.
    """

    return ImageOps.exif_transpose(image)


# ==================================================
# 2. BACKGROUND REMOVAL (OPTIONAL)
# ==================================================

def remove_background(image):
    """
    Remove background using the rembg library.

    Returns an RGBA image with transparency.
    """

    try:
        from rembg import remove

        image = image.convert("RGBA")

        result = remove(image)

        return result.convert("RGBA")

    except ImportError:
        raise RuntimeError(
            "rembg is not installed. "
            "Install it using: pip install rembg[cpu]"
        )


# ==================================================
# 3. TRANSPARENCY FLATTENING
# ==================================================

def flatten_transparency(image):
    """
    Replace transparent areas with a white background.
    """

    image = image.convert("RGBA")

    background = Image.new(
        "RGBA",
        image.size,
        BACKGROUND_COLOR + (255,)
    )

    flattened = Image.alpha_composite(
        background,
        image
    )

    return flattened.convert("RGB")


# ==================================================
# 4. FORCE RGB
# ==================================================

def force_rgb(image):
    """
    Ensure standard 3-channel RGB format.
    """

    return image.convert("RGB")


# ==================================================
# 5. SMART CROP
# ==================================================

def calculate_saliency(image):
    """
    Calculate image saliency using OpenCV.

    Higher values indicate visually prominent regions.
    """

    image_np = np.array(image)

    image_bgr = cv2.cvtColor(
        image_np,
        cv2.COLOR_RGB2BGR
    )

    try:
        detector = (
            cv2.saliency
            .StaticSaliencySpectralResidual_create()
        )

        success, saliency = detector.computeSaliency(
            image_bgr
        )

        if success:
            return saliency.astype(np.float32)

    except (AttributeError, cv2.error):
        pass

    # Fallback: local contrast-based saliency.

    gray = cv2.cvtColor(
        image_bgr,
        cv2.COLOR_BGR2GRAY
    )

    local_mean = cv2.GaussianBlur(
        gray,
        (0, 0),
        15
    )

    saliency = np.abs(
        gray.astype(np.float32)
        - local_mean.astype(np.float32)
    )

    return saliency


def smart_crop(image, target_ratio=1.0):
    """
    Find a crop window containing the highest
    accumulated saliency.

    target_ratio = width / height
    """

    width, height = image.size

    if abs((width / height) - target_ratio) < 0.001:
        return image

    saliency = calculate_saliency(image)

    # ------------------------------------------
    # Wide image: crop horizontally
    # ------------------------------------------

    if width / height > target_ratio:

        crop_width = min(
            width,
            int(height * target_ratio)
        )

        if crop_width < 1:
            return image

        scores = np.sum(
            saliency,
            axis=0
        )

        cumulative = np.concatenate([
            [0],
            np.cumsum(scores)
        ])

        window_scores = (
            cumulative[crop_width:]
            - cumulative[:-crop_width]
        )

        x = int(np.argmax(window_scores))

        return image.crop((
            x,
            0,
            x + crop_width,
            height
        ))

    # ------------------------------------------
    # Tall image: crop vertically
    # ------------------------------------------

    else:

        crop_height = min(
            height,
            int(width / target_ratio)
        )

        if crop_height < 1:
            return image

        scores = np.sum(
            saliency,
            axis=1
        )

        cumulative = np.concatenate([
            [0],
            np.cumsum(scores)
        ])

        window_scores = (
            cumulative[crop_height:]
            - cumulative[:-crop_height]
        )

        y = int(np.argmax(window_scores))

        return image.crop((
            0,
            y,
            width,
            y + crop_height
        ))


# ==================================================
# 6. ASPECT RATIO CORRECTION
# ==================================================

def correct_aspect_ratio(
    image,
    grid_rows=GRID_ROWS,
    grid_cols=GRID_COLS
):
    """
    Correct aspect ratio without stretching.

    Adds white padding to the shorter dimension.
    """

    target_ratio = grid_cols / grid_rows

    width, height = image.size

    current_ratio = width / height

    if current_ratio > target_ratio:

        new_height = int(
            width / target_ratio
        )

        padding = max(
            0,
            new_height - height
        )

        top = padding // 2
        bottom = padding - top

        padding_color = Image.new(
            "RGB",
            (width, new_height),
            BACKGROUND_COLOR
        )

        padding_color.paste(
            image,
            (0, top)
        )

        return padding_color

    else:

        new_width = int(
            height * target_ratio
        )

        padding = max(
            0,
            new_width - width
        )

        left = padding // 2

        padding_color = Image.new(
            "RGB",
            (new_width, height),
            BACKGROUND_COLOR
        )

        padding_color.paste(
            image,
            (left, 0)
        )

        return padding_color


# ==================================================
# 7. GRAYSCALE CONVERSION
# ==================================================

def convert_to_grayscale(image):
    """
    Convert RGB image to grayscale luminance.
    """

    return image.convert("L")



# ==================================================
# 7b. IMAGE ENHANCEMENT
# ==================================================
#
# These steps run on the full-resolution grayscale
# image, before downscaling. They never change the
# mapping rule: darker pixels always become longer
# pushes. They only make the picture clearer first.
#
# ==================================================

MAX_WORKING_SIZE = 2000          # px, longest side
PAPER_TOLERANCE = 0.06           # how close to the paper color counts as paper
MIN_CONTRAST_RANGE = 30          # skip stretching nearly flat images
LINE_TARGET_WIDTH = 0.8          # thin lines are widened to 0.8 of a pin cell
ISOLATED_PIN_MAX_FRACTION = 0.25 # lone pins up to 25% of max height are removed
SHARP_EDGE_THRESHOLD = 0.4      # sharp mode: pin pushes if 40% of its square is dark


def limit_working_size(grayscale_np, max_size=MAX_WORKING_SIZE):
    """
    Shrink very large photos to a working size.

    Keeps processing fast. 2000 px is still about
    95 px per pin on a 21-pin grid, so no detail
    that the grid can show is lost.
    """

    height, width = grayscale_np.shape

    longest = max(height, width)

    if longest <= max_size:
        return grayscale_np

    scale = max_size / longest

    return cv2.resize(
        grayscale_np,
        (
            max(1, int(round(width * scale))),
            max(1, int(round(height * scale)))
        ),
        interpolation=cv2.INTER_AREA
    )


def estimate_background_level(grayscale_np, border_fraction=0.03):
    """
    Estimate the background brightness from the
    image border (median of the outer 3% on each side).
    """

    height, width = grayscale_np.shape

    band_y = max(1, int(height * border_fraction))
    band_x = max(1, int(width * border_fraction))

    border = np.concatenate([
        grayscale_np[:band_y, :].ravel(),
        grayscale_np[-band_y:, :].ravel(),
        grayscale_np[:, :band_x].ravel(),
        grayscale_np[:, -band_x:].ravel()
    ])

    return float(np.median(border))


def correct_uneven_lighting(grayscale_np, border_fraction=0.05):
    """
    Remove uneven lighting from photos of paper.

    Phone photos of a drawing are usually brighter on
    one side. Without this step the darker side of the
    paper would push pins. A smooth surface (2nd-order
    polynomial) is fitted to the image border, which is
    normally plain paper, and the image is divided by it.

    Clean digital images (even border) and images with
    a dark background are left unchanged.

    Returns (image, corrected: bool).
    """

    height, width = grayscale_np.shape

    # Work on a small copy for the fit.
    scale = 200.0 / max(height, width)

    small = cv2.resize(
        grayscale_np,
        (
            max(8, int(width * scale)),
            max(8, int(height * scale))
        ),
        interpolation=cv2.INTER_AREA
    )

    # Median blur hides pen strokes that touch the border.
    small = cv2.medianBlur(small, 5).astype(np.float32)

    sh, sw = small.shape

    band_y = max(2, int(sh * border_fraction))
    band_x = max(2, int(sw * border_fraction))

    border_mask = np.zeros((sh, sw), dtype=bool)
    border_mask[:band_y, :] = True
    border_mask[-band_y:, :] = True
    border_mask[:, :band_x] = True
    border_mask[:, -band_x:] = True

    values = small[border_mask]

    # Dark background or perfectly even border: skip.
    if np.median(values) < 100:
        return grayscale_np, False

    if np.percentile(values, 90) - np.percentile(values, 10) < 15:
        return grayscale_np, False

    yy, xx = np.nonzero(border_mask)

    xn = xx / sw
    yn = yy / sh

    design = np.stack([
        np.ones_like(xn), xn, yn, xn * xn, yn * yn, xn * yn
    ], axis=1)

    coeffs, *_ = np.linalg.lstsq(design, values, rcond=None)

    gx, gy = np.meshgrid(
        np.linspace(0, 1, width, dtype=np.float32),
        np.linspace(0, 1, height, dtype=np.float32)
    )

    illumination = (
        coeffs[0]
        + coeffs[1] * gx
        + coeffs[2] * gy
        + coeffs[3] * gx * gx
        + coeffs[4] * gy * gy
        + coeffs[5] * gx * gy
    )

    illumination = np.clip(illumination, 1.0, None)

    corrected = grayscale_np.astype(np.float32) / illumination * 255.0

    return np.clip(corrected, 0, 255).astype(np.uint8), True


def normalize_levels(grayscale_np):
    """
    Contrast stretch with paper whitening.

    - The darkest 1% of the image becomes black (0),
      so faint pencil or low-contrast photos still
      reach the full push.
    - Pixels close to the background (paper) color
      become pure white (255), so gray paper, shadows
      and texture in phone photos do not push pins.

    Returns (image, background_level).
    """

    gray = grayscale_np.astype(np.float32)

    background = estimate_background_level(grayscale_np)

    black = float(np.percentile(gray, 1))
    white = float(np.percentile(gray, 99))

    # Light background: treat everything close to
    # the paper color as paper.
    if background >= 128:

        white = min(white, background)

        white -= max(
            8.0,
            PAPER_TOLERANCE * (white - black)
        )

    # Very small drawings (less than 1% of pixels):
    # use the true darkest pixel instead.
    if white - black < MIN_CONTRAST_RANGE:
        black = float(gray.min())

    # Nearly flat image (blank page): leave unchanged.
    if white - black < MIN_CONTRAST_RANGE:
        return grayscale_np, background

    stretched = (gray - black) / (white - black)

    stretched = np.clip(stretched, 0.0, 1.0) * 255.0

    return stretched.astype(np.uint8), background


def reinforce_thin_lines(
    grayscale_np,
    grid_rows=GRID_ROWS,
    grid_cols=GRID_COLS,
    target_width=LINE_TARGET_WIDTH,
    clean_drawing=False
):
    """
    Widen dark lines that are too thin to survive
    downscaling.

    A 2 px line in a 10 px pin cell averages to light
    gray and would almost disappear. This step finds the
    thin parts of the drawing locally (parts narrower
    than 0.8 of a pin cell) and widens only those. Thick
    filled shapes in the same drawing are not changed, so
    a filled star next to an outlined square works.

    Only clean drawings (almost all pixels black or white,
    or clean_drawing=True for colored canvas drawings) are
    changed. Photos are left as they are.

    Returns (image, widened_by_px).
    """

    height, width = grayscale_np.shape

    cell = min(width / grid_cols, height / grid_rows)

    target = max(2, int(round(target_width * cell)))

    # Only clean drawings: at least 90% of pixels are
    # near black or near white.
    near_bw = np.count_nonzero(
        (grayscale_np < 40) | (grayscale_np > 215)
    ) / grayscale_np.size

    if near_bw < 0.9 and not clean_drawing:
        return grayscale_np, 0

    if clean_drawing:
        # Anything that is not white paper is a stroke,
        # including light colors.
        mask = np.where(grayscale_np < 235, 255, 0).astype(np.uint8)
    else:
        # Dark-stroke mask using Otsu's threshold.
        _, mask = cv2.threshold(
            grayscale_np,
            0,
            255,
            cv2.THRESH_BINARY_INV + cv2.THRESH_OTSU
        )

    if np.count_nonzero(mask) == 0:
        return grayscale_np, 0

    # Opening with a disk of the target width keeps only
    # the parts that are already wide enough.
    disk = cv2.getStructuringElement(
        cv2.MORPH_ELLIPSE,
        (target | 1, target | 1)
    )

    thick = cv2.morphologyEx(mask, cv2.MORPH_OPEN, disk)

    # Thin parts = strokes that are not part of (or right
    # next to) a thick shape. Excluding the area next to
    # thick shapes keeps the corners of filled shapes
    # from being treated as thin lines.
    near_thick = cv2.dilate(thick, disk)

    thin = cv2.bitwise_and(mask, cv2.bitwise_not(near_thick))

    if np.count_nonzero(thin) == 0:
        return grayscale_np, 0

    # Widen the thin parts so they become at least about
    # `target` pixels wide.
    grow = cv2.getStructuringElement(
        cv2.MORPH_ELLIPSE,
        ((target - 1) | 1, (target - 1) | 1)
    )

    widened_mask = cv2.dilate(thin, grow)

    # New dark pixels take the darkest nearby value, so
    # gray pencil stays gray and black stays black.
    darkest_nearby = cv2.erode(grayscale_np, grow)

    result = np.where(
        widened_mask > 0,
        np.minimum(grayscale_np, darkest_nearby),
        grayscale_np
    )

    return result.astype(np.uint8), ((target - 1) | 1) - 1


def remove_isolated_pins(
    height_map,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM,
    max_fraction=ISOLATED_PIN_MAX_FRACTION
):
    """
    Remove single low pins with no pushed neighbours.

    A lone pin at the lowest level is almost always
    noise (dust, a speck, JPEG artifacts) and is hard
    to interpret by touch. Higher lone pins are kept,
    because they are usually intentional dots.

    Returns (height_map, removed_count).
    """

    pushed = height_map > 0

    padded = np.pad(pushed, 1, mode="constant")

    neighbours = np.zeros(height_map.shape, dtype=np.int32)

    rows, cols = height_map.shape

    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            if dy == 0 and dx == 0:
                continue
            neighbours += padded[
                1 + dy:1 + dy + rows,
                1 + dx:1 + dx + cols
            ]

    isolated = (
        pushed
        & (neighbours == 0)
        & (height_map <= max_fraction * max_height_mm + 1e-6)
    )

    cleaned = height_map.copy()

    cleaned[isolated] = 0.0

    return cleaned, int(np.count_nonzero(isolated))


def sharpen_height_map(
    grayscale_full,
    grid_rows=GRID_ROWS,
    grid_cols=GRID_COLS,
    levels=HEIGHT_LEVELS,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM,
    invert=True,
    threshold=SHARP_EDGE_THRESHOLD
):
    """
    Sharp edges: each pin takes one clear level.

    Used for clean drawings. Instead of averaging a pin's
    square (which turns edges into in-between heights),
    every pixel is first given its own level, darker ->
    longer push. Then each pin takes the highest level
    that covers at least `threshold` (default 40%) of its
    square. Otherwise the pin stays down.

    - Black-and-white drawing: pins are 0 or full push.
    - Colored drawing: each color keeps its own height,
      with clean edges between colors.

    40% (not 50%) keeps thin lines that fall exactly on the
    border between two pins: each side is about 40%
    covered, so both pins push instead of the line
    disappearing.
    """

    gray = grayscale_full.astype(np.float32)

    if invert:
        gray = 255.0 - gray

    pixel_level = np.clip(
        np.round(gray / 255.0 * (levels - 1)),
        0,
        levels - 1
    ).astype(np.int32)

    height, width = pixel_level.shape

    ys = np.round(np.linspace(0, height, grid_rows + 1)).astype(int)
    xs = np.round(np.linspace(0, width, grid_cols + 1)).astype(int)

    step = max_height_mm / (levels - 1)

    height_map = np.zeros((grid_rows, grid_cols), dtype=np.float32)

    for r in range(grid_rows):
        for c in range(grid_cols):

            cell = pixel_level[ys[r]:ys[r + 1], xs[c]:xs[c + 1]]

            if cell.size == 0:
                continue

            counts = np.bincount(cell.ravel(), minlength=levels)

            # Fraction of the square at this level or higher
            covered = np.cumsum(counts[::-1])[::-1] / cell.size

            for level in range(levels - 1, 0, -1):
                if covered[level] >= threshold - 1e-6:
                    height_map[r, c] = level * step
                    break

    return height_map


# ==================================================
# 8. DOWNSCALING
# ==================================================

def downscale_image(
    grayscale_image,
    grid_rows=GRID_ROWS,
    grid_cols=GRID_COLS
):
    """
    Downscale to the exact tactile grid resolution.

    INTER_AREA is suitable for downscaling.
    """

    image_np = np.array(
        grayscale_image
    )

    resized = cv2.resize(
        image_np,
        (grid_cols, grid_rows),
        interpolation=cv2.INTER_AREA
    )

    return resized.astype(np.uint8)


# ==================================================
# 9. HEIGHT MAPPING
# ==================================================

def generate_height_map(
    grayscale_image,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM,
    invert=False
):
    """
    Convert grayscale intensity into physical
    rod displacement in millimeters.

    Normal mapping:

        Black (0)   -> 0 mm
        White (255) -> maximum height

    Inverted mapping:

        Black (0)   -> maximum height
        White (255) -> 0 mm
    """

    normalized = (
        grayscale_image.astype(np.float32) / 255.0
    )

    if invert:
        normalized = 1.0 - normalized

    height_map = normalized * max_height_mm

    return height_map.astype(np.float32)


# ==================================================
# 10. LEVELS QUANTIZATION
# ==================================================

def quantize_height_map(
    height_map,
    levels=HEIGHT_LEVELS,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM
):
    """
    Convert continuous heights into discrete levels.

    Example: 5 levels over 60 mm.

        Level 0 ->  0 mm
        Level 1 -> 15 mm
        Level 2 -> 30 mm
        Level 3 -> 45 mm
        Level 4 -> 60 mm
    """

    if levels < 2 or levels > 256:
        raise ValueError(
            "Levels must be between 2 and 256."
        )

    step = max_height_mm / (levels - 1)

    quantized = np.round(
        height_map / step
    ) * step

    quantized = np.clip(
        quantized,
        0,
        max_height_mm
    )

    return quantized.astype(np.float32)


# ==================================================
# 11. MATRIX VISUALIZATION
# ==================================================

def save_matrix_visual(
    matrix,
    filename,
    output_dir=OUTPUT_DIR,
    value_type="grayscale",
    max_height_mm=MAX_ROD_DISPLACEMENT_MM
):
    """
    Generate an annotated matrix visualization.

    Features:
        - Numerical values inside each cell.
        - Grayscale cell backgrounds.
        - Row and column indices.
        - Cell borders.

    value_type:
        grayscale -> values from 0 to 255
        height    -> displacement in millimeters
    """

    rows, cols = matrix.shape

    CELL_SIZE = 34

    LEFT_MARGIN = 40
    TOP_MARGIN = 40
    RIGHT_MARGIN = 10
    BOTTOM_MARGIN = 10

    image_width = (
        LEFT_MARGIN
        + cols * CELL_SIZE
        + RIGHT_MARGIN
    )

    image_height = (
        TOP_MARGIN
        + rows * CELL_SIZE
        + BOTTOM_MARGIN
    )

    canvas = Image.new(
        "RGB",
        (image_width, image_height),
        (245, 245, 245)
    )

    draw = ImageDraw.Draw(canvas)

    # ------------------------------------------
    # Fonts
    # ------------------------------------------

    try:
        font = ImageFont.truetype(
            "arial.ttf",
            11
        )

        header_font = ImageFont.truetype(
            "arial.ttf",
            10
        )

    except OSError:

        font = ImageFont.load_default()
        header_font = ImageFont.load_default()

    # ------------------------------------------
    # Column labels
    # ------------------------------------------

    for col in range(cols):

        x = (
            LEFT_MARGIN
            + col * CELL_SIZE
            + CELL_SIZE // 2
        )

        draw.text(
            (x, 15),
            str(col + 1),
            fill=(0, 0, 0),
            font=header_font,
            anchor="mm"
        )

    # ------------------------------------------
    # Row labels
    # ------------------------------------------

    for row in range(rows):

        y = (
            TOP_MARGIN
            + row * CELL_SIZE
            + CELL_SIZE // 2
        )

        draw.text(
            (20, y),
            str(row + 1),
            fill=(0, 0, 0),
            font=header_font,
            anchor="mm"
        )

    # ------------------------------------------
    # Draw matrix cells
    # ------------------------------------------

    for row in range(rows):

        for col in range(cols):

            value = float(
                matrix[row, col]
            )

            x1 = LEFT_MARGIN + col * CELL_SIZE
            y1 = TOP_MARGIN + row * CELL_SIZE

            x2 = x1 + CELL_SIZE
            y2 = y1 + CELL_SIZE

            # Grayscale visualization.
            if value_type == "grayscale":

                intensity = int(
                    np.clip(value, 0, 255)
                )

                display_value = str(
                    intensity
                )

            # Physical height visualization.
            elif value_type == "height":

                intensity = int(
                    np.clip(
                        value / max_height_mm * 255,
                        0,
                        255
                    )
                )

                display_value = f"{value:.0f}"

            else:

                raise ValueError(
                    "value_type must be grayscale or height."
                )

            cell_color = (
                intensity,
                intensity,
                intensity
            )

            # Draw background and border.
            draw.rectangle(
                (x1, y1, x2, y2),
                fill=cell_color,
                outline=(120, 120, 120),
                width=1
            )

            # Choose readable text color.
            text_color = (
                (255, 255, 255)
                if intensity < 128
                else (0, 0, 0)
            )

            # Center the numerical value.
            center_x = x1 + CELL_SIZE // 2
            center_y = y1 + CELL_SIZE // 2

            draw.text(
                (center_x, center_y),
                display_value,
                fill=text_color,
                font=font,
                anchor="mm"
            )

    # ------------------------------------------
    # Save visualization
    # ------------------------------------------

    os.makedirs(
        output_dir,
        exist_ok=True
    )

    output_path = os.path.join(
        output_dir,
        filename
    )

    canvas.save(output_path)

    print(
        f"Matrix visualization saved: {output_path}"
    )


# ==================================================
# 12. SAVE ALL OUTPUT FILES
# ==================================================

def save_results(
    processed_image,
    grayscale_image,
    height_map,
    output_dir=OUTPUT_DIR,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM,
    levels=HEIGHT_LEVELS
):

    os.makedirs(
        output_dir,
        exist_ok=True
    )

    grid_rows, grid_cols = height_map.shape

    # ------------------------------------------
    # 1. Processed RGB image
    # ------------------------------------------

    processed_image.save(
        os.path.join(
            output_dir,
            "processed_image.png"
        )
    )

    # ------------------------------------------
    # 2. Grayscale image
    # ------------------------------------------

    Image.fromarray(
        grayscale_image.astype(np.uint8)
    ).save(
        os.path.join(
            output_dir,
            "grayscale_image.png"
        )
    )

    # ------------------------------------------
    # 3. Enlarged height map preview
    # ------------------------------------------

    preview = (
        height_map / max_height_mm * 255
    ).clip(
        0,
        255
    ).astype(np.uint8)

    Image.fromarray(preview).resize(
        (
            grid_cols * 20,
            grid_rows * 20
        ),
        Image.Resampling.NEAREST
    ).save(
        os.path.join(
            output_dir,
            "height_map.png"
        )
    )

    # ------------------------------------------
    # 4. Grayscale matrix CSV
    # ------------------------------------------

    np.savetxt(
        os.path.join(
            output_dir,
            "grayscale_matrix.csv"
        ),
        grayscale_image,
        delimiter=",",
        fmt="%d"
    )

    # ------------------------------------------
    # 5. Height matrix CSV
    # ------------------------------------------

    np.savetxt(
        os.path.join(
            output_dir,
            "height_matrix.csv"
        ),
        height_map,
        delimiter=",",
        fmt="%.2f"
    )

    # ------------------------------------------
    # 6. Height matrix NPY
    # ------------------------------------------

    np.save(
        os.path.join(
            output_dir,
            "height_matrix.npy"
        ),
        height_map
    )

    # ------------------------------------------
    # 7. Height matrix JSON
    # ------------------------------------------

    json_data = {
        "rows": grid_rows,
        "columns": grid_cols,
        "total_rods": int(height_map.size),
        "max_displacement_mm": float(max_height_mm),
        "levels": int(levels),
        "height_matrix_mm": height_map.tolist()
    }

    with open(
        os.path.join(
            output_dir,
            "height_matrix.json"
        ),
        "w"
    ) as file:

        json.dump(
            json_data,
            file,
            indent=4
        )

    # ------------------------------------------
    # 8. Grayscale matrix visualization
    # ------------------------------------------

    save_matrix_visual(
        grayscale_image,
        filename="grayscale_matrix_visual.png",
        output_dir=output_dir,
        value_type="grayscale",
        max_height_mm=max_height_mm
    )

    # ------------------------------------------
    # 9. Height matrix visualization
    # ------------------------------------------

    save_matrix_visual(
        height_map,
        filename="height_matrix_visual.png",
        output_dir=output_dir,
        value_type="height",
        max_height_mm=max_height_mm
    )

    # ------------------------------------------
    # 10. Print saved files
    # ------------------------------------------

    print("\n========== SAVED OUTPUTS ==========")

    print("Processed image: processed_image.png")
    print("Grayscale image: grayscale_image.png")
    print("Height map: height_map.png")

    print("Grayscale CSV: grayscale_matrix.csv")
    print("Height CSV: height_matrix.csv")
    print("Height NPY: height_matrix.npy")
    print("Height JSON: height_matrix.json")

    print("Enhanced image: enhanced_image.png")
    print("Grayscale visualization: grayscale_matrix_visual.png")
    print("Height visualization: height_matrix_visual.png")

    print("\nGrid:", height_map.shape)
    print("Total rods:", height_map.size)

    print("===================================\n")



# ==================================================
# 12b. ARDUINO HEADER EXPORT (heightmap.h)
# ==================================================

def save_arduino_header(
    height_map,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM,
    output_dir=OUTPUT_DIR,
    flip_horizontal=False,
    source_name=""
):
    """
    Write heightmap.h for the Arduino sketch.

    Each height in mm is converted to a level 0..255:
        0 mm             -> 0   (no push)
        max_height_mm    -> 255 (full push)

    The Arduino converts it back with:
        depth_mm = level / 255.0 * MAX_PUSH_MM
    so MAX_PUSH_MM on the Arduino must equal max_height_mm here.

    Row 0 = TOP of the image, column 0 = column 1 of the machine.
    """

    levels_255 = np.clip(
        np.round(height_map / max_height_mm * 255),
        0,
        255
    ).astype(np.uint8)

    if flip_horizontal:
        levels_255 = np.fliplr(levels_255)

    rows, cols = levels_255.shape

    os.makedirs(output_dir, exist_ok=True)
    output_path = os.path.join(output_dir, "heightmap.h")

    with open(output_path, "w") as f:
        f.write(f"// Generated by Feel2See from: {source_name}\n")
        f.write(f"// Max displacement: {max_height_mm} mm\n")
        f.write("#pragma once\n#include <avr/pgmspace.h>\n\n")
        f.write(f"#define HM_ROWS {rows}\n")
        f.write(f"#define HM_COLS {cols}\n\n")
        f.write("// 0 = no push ... 255 = full push\n")
        f.write("// Row 0 = TOP of the image, column 0 = machine column 1\n")
        f.write("const uint8_t heightmap[HM_ROWS][HM_COLS] PROGMEM = {\n")
        for r in range(rows):
            values = ", ".join(f"{v:3d}" for v in levels_255[r])
            f.write(f"  {{{values}}},\n")
        f.write("};\n")

    print(f"Arduino header saved: {output_path}")


# ==================================================
# 13. COMPLETE FEEL2SEE PIPELINE
# ==================================================

def process_image(
    image_path,
    use_background_removal=False,
    grid_rows=GRID_ROWS,
    grid_cols=GRID_COLS,
    max_height_mm=MAX_ROD_DISPLACEMENT_MM,
    levels=HEIGHT_LEVELS,
    invert_heights=True,
    flip_horizontal=False,
    enhance=True,
    sharp_edges=False,
    is_drawing=False
):
    """
    Full Feel2See pipeline.

    invert_heights=True keeps the Feel2See rule:
    darker color -> longer push.

    sharp_edges=True gives every pin one clear level with
    no in-between edges (for clean drawings). Photos should
    keep it off.

    is_drawing=True means the image comes from the drawing
    canvas: its colors are exact, so lighting correction
    and contrast stretching are skipped (a light color
    stays a short push), and thin lines of any color are
    widened.

    enhance=True turns on the enhancement steps
    (contrast/paper normalization, thin-line
    reinforcement, isolated pin removal).
    """

    print("\n")
    print("======================================")
    print("       FEEL2SEE IMAGE PROCESSING")
    print("======================================")

    # ------------------------------------------
    # Validate configuration
    # ------------------------------------------

    if not os.path.isfile(image_path):
        raise FileNotFoundError(
            f"Image not found: {image_path}"
        )

    if grid_rows < 1 or grid_cols < 1:
        raise ValueError(
            "Grid dimensions must be positive."
        )

    if max_height_mm <= 0:
        raise ValueError(
            "Maximum height must be positive."
        )

    if levels < 2 or levels > 256:
        raise ValueError(
            "Levels must be between 2 and 256."
        )

    # ------------------------------------------
    # 1. Load image
    # ------------------------------------------

    with Image.open(image_path) as source:

        image = source.copy()

    print("\nInput image:", image.size)
    print("Input format:", image.format if image.format else "Unknown")

    # ------------------------------------------
    # 2. EXIF orientation correction
    # ------------------------------------------

    image = correct_exif(image)

    print("[1/13] EXIF orientation corrected")

    # ------------------------------------------
    # 3. Optional background removal
    # ------------------------------------------

    if use_background_removal:

        image = remove_background(image)

        print("[2/13] Background removed")

    else:

        print("[2/13] Background removal skipped")

    # ------------------------------------------
    # 4. Transparency flattening
    # ------------------------------------------

    image = flatten_transparency(image)

    print("[3/13] Transparency flattened")

    # ------------------------------------------
    # 5. Force RGB
    # ------------------------------------------

    image = force_rgb(image)

    print("[4/13] RGB conversion completed")

    # ------------------------------------------
    # 6. Smart crop
    # ------------------------------------------

    target_ratio = grid_cols / grid_rows

    image = smart_crop(
        image,
        target_ratio=target_ratio
    )

    print("[5/13] Smart crop completed")

    # ------------------------------------------
    # 7. Aspect ratio correction
    # ------------------------------------------

    image = correct_aspect_ratio(
        image,
        grid_rows=grid_rows,
        grid_cols=grid_cols
    )

    print("[6/13] Aspect ratio corrected")

    # ------------------------------------------
    # 8. Grayscale conversion
    # ------------------------------------------

    grayscale = convert_to_grayscale(
        image
    )

    print("[7/13] Grayscale conversion completed")

    grayscale_full = np.array(grayscale)

    # ------------------------------------------
    # 9. Enhancement (full resolution)
    # ------------------------------------------

    if enhance:

        grayscale_full = limit_working_size(
            grayscale_full
        )

        if is_drawing:

            background = 255

            print("[8/13] Clean drawing: colors kept exactly as drawn")

        else:

            grayscale_full, lit = correct_uneven_lighting(
                grayscale_full
            )

            if lit:
                print("        Uneven lighting corrected")

            grayscale_full, background = normalize_levels(
                grayscale_full
            )

            print(
                f"[8/13] Contrast and paper normalized "
                f"(background level {background:.0f})"
            )

        if background < 128 and invert_heights:
            print(
                "        Note: dark background detected. "
                "Dark areas push, so most pins will push. "
                "Try background removal for this image."
            )

        grayscale_full, widened = reinforce_thin_lines(
            grayscale_full,
            grid_rows=grid_rows,
            grid_cols=grid_cols,
            clean_drawing=is_drawing
        )

        if widened:
            print(
                f"[9/13] Thin lines widened by {widened} px"
            )
        else:
            print("[9/13] Thin-line reinforcement not needed")

    else:

        print("[8/13] Enhancement skipped")
        print("[9/13] Thin-line reinforcement skipped")

    enhanced_image = Image.fromarray(grayscale_full)

    # ------------------------------------------
    # 10. Downscaling
    # ------------------------------------------

    grayscale_np = downscale_image(
        enhanced_image,
        grid_rows=grid_rows,
        grid_cols=grid_cols
    )

    print("[10/13] Downscaling completed")

    # ------------------------------------------
    # 11. Height mapping (darker -> longer push)
    # ------------------------------------------

    height_map = generate_height_map(
        grayscale_np,
        max_height_mm=max_height_mm,
        invert=invert_heights
    )

    print("[11/13] Height mapping completed")

    # ------------------------------------------
    # 12. Levels quantization
    # ------------------------------------------

    if sharp_edges:

        height_map = sharpen_height_map(
            grayscale_full,
            grid_rows=grid_rows,
            grid_cols=grid_cols,
            levels=levels,
            max_height_mm=max_height_mm,
            invert=invert_heights
        )

        print(
            f"[12/13] Sharp edges: one clear level per pin "
            f"(threshold {SHARP_EDGE_THRESHOLD:.0%})"
        )

    else:

        height_map = quantize_height_map(
            height_map,
            levels=levels,
            max_height_mm=max_height_mm
        )

        print("[12/13] Levels quantization completed")

    # ------------------------------------------
    # 13. Isolated pin cleanup
    # ------------------------------------------

    if enhance:

        height_map, removed = remove_isolated_pins(
            height_map,
            max_height_mm=max_height_mm
        )

        print(f"[13/13] Isolated pins removed: {removed}")

    else:

        print("[13/13] Isolated pin cleanup skipped")

    os.makedirs(OUTPUT_DIR, exist_ok=True)

    enhanced_image.save(
        os.path.join(OUTPUT_DIR, "enhanced_image.png")
    )

    # ------------------------------------------
    # Save results
    # ------------------------------------------

    save_results(
        processed_image=image,
        grayscale_image=grayscale_np,
        height_map=height_map,
        output_dir=OUTPUT_DIR,
        max_height_mm=max_height_mm,
        levels=levels
    )

    save_arduino_header(
        height_map,
        max_height_mm=max_height_mm,
        output_dir=OUTPUT_DIR,
        flip_horizontal=flip_horizontal,
        source_name=os.path.basename(image_path)
    )

    # ------------------------------------------
    # Final processing information
    # ------------------------------------------

    print("======================================")
    print("          PROCESSING RESULT")
    print("======================================")

    print(f"Grid dimensions: {grid_rows} x {grid_cols}")

    print(f"Total rods: {grid_rows * grid_cols}")

    print(
        f"Maximum displacement: {max_height_mm} mm"
    )

    print(f"Number of levels: {levels}")

    print("Matrix shape:", height_map.shape)

    print(
        f"Minimum height: {height_map.min():.2f} mm"
    )

    print(
        f"Maximum height: {height_map.max():.2f} mm"
    )

    print("\nAvailable height levels:")

    for level in range(levels):

        height = (
            level * max_height_mm / (levels - 1)
        )

        print(
            f"Level {level}: {height:.2f} mm"
        )

    print("\nOutput directory:", OUTPUT_DIR)

    print("\nProcessing completed successfully!")

    return height_map

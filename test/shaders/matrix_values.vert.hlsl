/*
  Numeric value contract for matrix major-order conversion.

  Every result is computed from static const matrices with literal values,
  so DXC constant-folds the whole shader into scalar float constants. Those
  constants are the matrix multiplication semantics made observable: a
  converter that reinterprets byte layout instead of preserving math will
  produce different numbers on at least one backend.

  The same folded values must appear regardless of whether the target
  backend stores the matrices row-major or column-major, so the test
  compares the resulting values rather than compiler-specific text.
*/

/* Default (column-major) asymmetric 2x3 matrix. Literals fill column 0
   (rows 0..2) followed by column 1. */
static const float2x3 columnMatrix = {
    1.0, 2.0, 3.0,
    4.0, 5.0, 6.0
};

/* Explicit row-major 2x3 matrix with the same literals laid out by row. */
static const row_major float2x3 rowMatrix = {
    1.0, 2.0, 3.0,
    4.0, 5.0, 6.0
};

struct MatrixValueOutput
{
    float4 position : SV_POSITION;
};

MatrixValueOutput main(uint vertexID : SV_VertexID)
{
    MatrixValueOutput output;

    /* mul(2x3, float3) -> float2. Both storages contract the same logical
       matrix against the all-ones vector, so both must yield (6, 15). */
    float2 fromColumn = mul(columnMatrix, float3(1.0, 1.0, 1.0));
    float2 fromRow = mul(rowMatrix, float3(1.0, 1.0, 1.0));

    /* Explicit transpose swaps dimensions and element positions. */
    float3x2 transposedColumn = transpose(columnMatrix);
    float3x2 transposedRow = transpose(rowMatrix);

    /* Element probes, chosen so a row/column mix-up changes the result:
       tCol[0][1] = 4, tRow[1][0] = 2, col[1][0] = 4, row[0][1] = 2. */
    float probes = transposedColumn[0][1] + transposedRow[1][0]
                 + columnMatrix[1][0] + rowMatrix[0][1];

    output.position = float4(fromColumn.x, fromColumn.y,
                             fromRow.x + fromRow.y, probes);
    /* Expected constant result on every backend: (6, 15, 21, 12). */

    return output;
}

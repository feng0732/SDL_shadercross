/*
  Explicit transpose of row- and column-major matrices stored in a cbuffer.

  Because the matrix data only arrives at runtime, the transpose operations
  cannot be constant-folded away: OpTranspose must survive into SPIR-V and
  the HLSL/MSL backends must reproduce the swapped dimensions and element
  positions while keeping multiplication semantics identical.
*/

cbuffer TransposeBuf : register(b0, space1)
{
    /* Default column-major and explicit row-major asymmetric matrices. */
    float2x3 columnMatrix;
    row_major float2x3 rowMatrix;
};

struct TransposeOutput
{
    float4 position : SV_POSITION;
};

TransposeOutput main(uint vertexID : SV_VertexID)
{
    TransposeOutput output;

    /* Both transposes swap a 2x3 matrix into a 3x2 matrix. */
    float3x2 transposedColumn = transpose(columnMatrix);
    float3x2 transposedRow = transpose(rowMatrix);

    uint row = vertexID % 2u;

    /* Index order must be preserved: [row][column] element addressing. */
    output.position = float4(
        transposedColumn[row][0],
        transposedRow[row][1],
        columnMatrix[0][1],
        rowMatrix[1][2]);

    return output;
}

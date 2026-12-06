/*
  Resource layout contract for matrix row/column-major conversion.

  The matrix members mix default (column-major) and explicit row_major
  storage, asymmetric dimensions, a matrix array and plain scalar/vector
  members. Every member is consumed so that dead-code elimination cannot
  remove them; the SPIR-V member decorations (Offset, MatrixStride,
  RowMajor) are the cross-backend layout contract under test.
*/

cbuffer MatrixLayoutBuf : register(b0, space1)
{
    /* Default layout: column-major square matrix. */
    float4x4 colMat;
    /* Explicit row-major square matrix. */
    row_major float4x4 rowMat;
    /* Asymmetric matrices in both row- and column-major storage. */
    row_major float2x3 row2x3;
    row_major float3x2 row3x2;
    float3x2 col3x2;
    /* Matrix array member: row-major, three elements. */
    row_major float2x2 matArray[3];
    /* Existing scalar and vector members must keep their layout. */
    float scalarMember;
    float3 vectorMember;
};

struct MatrixLayoutOutput
{
    float4 position : SV_POSITION;
};

MatrixLayoutOutput main(uint vertexID : SV_VertexID)
{
    MatrixLayoutOutput output;

    /* mul() contractions keep multiplication semantics, not byte order. */
    float2 asymmetric = mul(row2x3, float3(1.0, 2.0, 3.0));
    float3 otherAsymmetric = mul(row3x2, float2(1.0, 2.0));
    float3 columnAsymmetric = mul(col3x2, float2(1.0, 2.0));

    output.position = mul(colMat, float4(asymmetric, 0.0, 1.0));
    output.position += mul(rowMat, float4(0.0, 0.0, 0.0, 1.0));
    output.position += float4(otherAsymmetric, 1.0);
    output.position += float4(columnAsymmetric, 1.0);

    /* Dynamic indexing forces the matrix array to survive codegen. */
    uint arrayIndex = vertexID % 3u;
    output.position += float4(matArray[arrayIndex][0].xy, scalarMember, vectorMember.x);

    return output;
}

/*
  Regression guard for scalar and vector conversion alongside matrices.

  Matrix major-order work must not alter how plain scalars and vectors are
  laid out, decorated or transpiled. The struct deliberately interleaves
  non-matrix members with a matrix so offset bookkeeping is exercised.
*/

cbuffer ScalarVectorBuf : register(b0, space1)
{
    float  scalarA;
    float2 vector2Member;
    row_major float2x2 matrixMember;
    float4 vector4Member;
    float  scalarB;
    int    integerMember;
};

struct ScalarVectorOutput
{
    float4 position : SV_POSITION;
};

ScalarVectorOutput main(uint vertexID : SV_VertexID)
{
    ScalarVectorOutput output;

    float2 matrixProduct = mul(matrixMember, float2(scalarA, scalarB));

    output.position = float4(
        vector2Member.x + matrixProduct.x,
        vector2Member.y + matrixProduct.y,
        vector4Member.z,
        (float) integerMember);

    return output;
}

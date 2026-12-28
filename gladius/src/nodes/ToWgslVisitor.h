#pragma once

#include "EvaluatorChannel.h"
#include "InlineExpressionKey.h"
#include "NodeBase.h"
#include "OutputPortReferenceAnalyzer.h"
#include "Visitor.h"
#include "nodesfwd.h"

#include <array>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace gladius::nodes
{
    /**
     * @brief Emits a pure analytic Gladius model evaluator in WGSL.
     *
      * Resource-backed nodes are deliberately rejected until their WebGPU binding ABI is implemented.
      * Modifiable scalar, vec3, and Matrix4x4 values use the generated parameter storage binding.
     */
    class ToWgslVisitor final : public Visitor
    {
      public:
        using ParameterLookupIndices = std::map<ParameterId, int>;

        void setModel(Model * model) override;
        void setAssembly(Assembly const * assembly) noexcept;
        void write(std::ostream & out) const;
        [[nodiscard]] std::size_t getRequiredParameterCount() const noexcept;
        [[nodiscard]] bool usesParameter(ParameterId parameterId) const noexcept;

        /// Use externally assigned indices without mutating parameters in the visited model.
        void setParameterLookupIndices(ParameterLookupIndices const * indices) noexcept;

        /// Buffer numeric literals too, without changing persisted/OpenCL modifiability.
        void setBufferNumericLiterals(bool enabled);

        /// @brief Select the End-node channel returned by the generated entry point.
        /// Must be set before the model is visited; defaults to ShapeAndColor.
        void setEvaluatorChannel(EvaluatorChannel channel);
        [[nodiscard]] EvaluatorChannel getEvaluatorChannel() const noexcept;

        /// @brief One graph value marshalled through the flat parameter storage binding.
        struct FunctionArgumentDescriptor
        {
            std::string name;
            std::string wgslType;
            std::size_t components{};
        };

        /// @brief One graph output of a generated function-signature entry point.
        struct FunctionOutputDescriptor
        {
            std::string graphName;
            std::string wgslName;
            std::string wgslType;
            std::size_t components{};
        };

        /// @brief Input and output layout of a generated EvaluatorChannel::FunctionSignature entry point.
        /// Both lists are in generated-code order, which is also the order used to marshal values
        /// through the positional parameter binding.
        struct FunctionSignatureDescriptor
        {
            std::string entryPointName;
            std::string resultTypeName;
            std::vector<FunctionArgumentDescriptor> arguments;
            std::vector<FunctionOutputDescriptor> outputs;
            std::size_t argumentComponents{};
            std::size_t outputComponents{};
        };

        /// @brief Layout of the last generated function-signature entry point (empty for other channels).
        [[nodiscard]] FunctionSignatureDescriptor getFunctionSignature() const;

        void visit(Begin & beginning) override;
        void visit(End & ending) override;
        void visit(ConstantScalar & constantScalar) override;
        void visit(ConstantVector & constantVector) override;
        void visit(ConstantMatrix & constantMatrix) override;
        void visit(ComposeVector & composeVector) override;
        void visit(ComposeMatrix & composeMatrix) override;
        void visit(ComposeMatrixFromColumns & composeMatrixFromColumns) override;
        void visit(ComposeMatrixFromRows & composeMatrixFromRows) override;
        void visit(DecomposeMatrix & decomposeMatrix) override;
        void visit(Addition & addition) override;
        void visit(Multiplication & multiplication) override;
        void visit(Subtraction & subtraction) override;
        void visit(Division & division) override;
        void visit(DotProduct & dotProduct) override;
        void visit(CrossProduct & crossProduct) override;
        void visit(Length & length) override;
        void visit(Min & min) override;
        void visit(Max & max) override;
        void visit(Abs & abs) override;
        void visit(Sqrt & sqrt) override;
        void visit(Pow & pow) override;
        void visit(Mix & mix) override;
        void visit(Clamp & clamp) override;
        void visit(Sine & sine) override;
        void visit(Cosine & cosine) override;
        void visit(Tangent & tangent) override;
        void visit(ArcSin & arcSin) override;
        void visit(ArcCos & arcCos) override;
        void visit(ArcTan & arcTan) override;
        void visit(Fmod & fmod) override;
        void visit(Mod & mod) override;
        void visit(DecomposeVector & decomposeVector) override;
        void visit(ArcTan2 & arcTan2) override;
        void visit(Exp & exp) override;
        void visit(Log & log) override;
        void visit(Log2 & log2) override;
        void visit(Log10 & log10) override;
        void visit(Select & select) override;
        void visit(SinH & sinh) override;
        void visit(CosH & cosh) override;
        void visit(TanH & tanh) override;
        void visit(Round & round) override;
        void visit(Ceil & ceil) override;
        void visit(Floor & floor) override;
        void visit(Sign & sign) override;
        void visit(Fract & fract) override;
        void visit(VectorFromScalar & vectorFromScalar) override;
        void visit(BoxMinMax & boxMinMax) override;
        void visit(MatrixVectorMultiplication & matrixVectorMultiplication) override;
        void visit(Transformation & transformation) override;
        void visit(Transpose & transpose) override;
        void visit(Resource & resource) override;
        void visit(ImageSampler & imageSampler) override;
        void visit(SignedDistanceToMesh & signedDistanceToMesh) override;
        void visit(UnsignedDistanceToMesh & unsignedDistanceToMesh) override;
        void visit(SignedDistanceToBeamLattice & signedDistanceToBeamLattice) override;
        void visit(FunctionCall & functionCall) override;

      private:
        struct HelperSignature
        {
            std::string functionName;
            std::string structName;
            std::vector<std::string> inputNames;
            std::vector<std::string> outputNames;
            std::vector<std::string> outputWgslTypes;
            bool singleOutput{false};
        };

        void emitHelperFunction(ResourceId functionId, Model & callee);
        void setHelperMode(std::string functionName, HelperSignature const * signature) noexcept;

        void emitFunctionSignatureEntry(Begin & beginning);
        void emitFunctionSignatureOutputs(End & ending);
        void emitFunctionRecordAdapter();
        [[nodiscard]] std::vector<FunctionOutputDescriptor> functionSignatureOutputDeclarations();

        [[nodiscard]] bool beginNode(NodeBase const & node);
        [[nodiscard]] bool shouldInlineOutput(NodeBase const & node, std::string const & portName) const;
        [[nodiscard]] std::string resolveParameter(IParameter const & parameter);
        [[nodiscard]] std::string resolveStaticValue(IParameter const & parameter);
        template <typename Formatter, typename... Inputs>
        void emitComponentWiseOperation(NodeBase & node,
                                        std::string const & outputName,
                                        Formatter const & formatExpression,
                                        Inputs const &... inputs);
        void emitUnaryOperation(NodeBase & node, std::string const & operation, float scale = 1.f);
        void emitBinaryOperation(NodeBase & node, std::string const & operation);
        void emitValue(NodeBase const & node,
                       std::string const & portName,
                       std::string const & typeName,
                       std::string expression);

        /// @brief Emit a temporary for an expression that is consumed more than once.
        /// Returns the input unchanged when it already is a simple identifier.
        [[nodiscard]] std::string materializeExpression(std::string const & typeName,
                                                        std::string expression,
                                                        std::string const & hint);

        [[nodiscard]] static std::string composeMatrixExpression(std::array<std::string, 16> const & values);

        std::stringstream m_helperDefinitions;
        std::stringstream m_definition;
        std::set<NodeId> m_visitedNodes;
        std::map<ResourceId, HelperSignature> m_emittedHelpers;
        Assembly const * m_assembly{};
        std::string m_helperFunctionName;
        HelperSignature const * m_helperSignature{};
        mutable ChannelDependencySelector m_channelSelector;
        mutable OutputPortReferenceAnalyzer m_referenceAnalyzer;
        mutable bool m_referenceAnalysisPerformed{};
        std::unordered_map<InlineExpressionKey, std::string, InlineExpressionKeyHash>
          m_inlineExpressions;
        std::unordered_map<ParameterId, std::string> m_parameterExpressions;
        mutable std::size_t m_requiredParameterCount{};
        mutable std::set<ParameterId> m_requiredParameterIds;
        ParameterLookupIndices const * m_parameterLookupIndices{};
        bool m_functionClosed{};
        bool m_bufferNumericLiterals{};
        FunctionSignatureDescriptor m_functionSignature{};
    };
}

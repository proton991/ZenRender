#include <ZenRender/Renderer/ScenePipeline.h>
#include <cstdio>

int main()
{
    zen::rc::RenderPipeline   source;
    zen::rc::RenderPipeline   restored;
    zen::rc::RenderDiagnostic diagnostic;
    std::string               bytes;
    std::string               roundTrip;
    std::string               error;
    bool valid = zen::rc::CreateScenePipeline(source) && source.Validate(diagnostic) && source.Save(bytes, error)
              && restored.Load(bytes, source.registry, error) && restored.Validate(diagnostic)
              && restored.Save(roundTrip, error) && roundTrip == bytes;
    if (valid)
    {
        // The probe stage is optional. PixelGather selects the final signal even
        // when it simply forwards probes. Wiring the provisional pin directly
        // would drop pixel lighting while diagnostics still report active GI.
        bool rejected = false;
        for (zen::rc::RenderStep& step : restored.steps)
        {
            if (step.type == "Lighting")
            {
                for (zen::rc::RenderConnection& input : step.inputs)
                {
                    if (input.name == "sources")
                    {
                        input.source = {"ScreenProbeGather", "probeSources"};
                        rejected =
                            !restored.Validate(diagnostic) && diagnostic.instance == step.name && diagnostic.port == input.name;
                    }
                }
            }
        }
        valid = rejected;
    }
    if (!valid)
    {
        std::fprintf(stderr, "Scene pipeline round trip failed. %s %s\n", diagnostic.message.c_str(), error.c_str());
    }
    return valid ? 0 : 1;
}

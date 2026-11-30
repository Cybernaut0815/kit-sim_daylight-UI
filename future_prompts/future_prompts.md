# List of future prompts

## Prompt 1

___
2026|11|20 - 11:28 am

~~Please consider renaming Mesh to SimulationMesh to make sure that it is exclusively for this repo and does not create problems being used in other contexts
Is there a smart way to do this without the agent having to go over each file, which would end up very slow and expensive?
Also please make the examples more human-readable and add way more comments to explain the steps~~
*implemented*

## Prompt 2

___
2026|11|20 - 11:01 am

~~Please have a look at the frontend of this
Create a new branch on this~~

~~The frontend should have a second tab - so do not touch the right and left panel of the current daylight, but there should be a new tab for the view analysis, only featuring the view settings and results
But it should of course reference the same USD model, also transparencies and so on
But what is blocking/receiving for the analysis should be independent in the 2 sets, because that can sometimes be different for daylight and views~~

~~In the @kit-sim_daylight_frontend/CLAUDE.md there is still a reference to the zha-ui - but that should be updated to the actual UI used, which is the kitforge UI package and skill now~~
*implemented*

## Prompt 3

___
2026|11|22 - 01:18 am

~~Please have a look into the simulation meshes
At the moment, if set on faces, it always returns triangles, even if the faces are quads - please try to fix this
Also if I have disconnected parts of the same mesh, but the vertices are at the same location, they should not get the view direction from the joined edge, but should be kept separate for the analysis
For visualization, the meshes are joined if they have common vertices and also need to be tris for visualization in three.js, but the visualization should keep the original mesh shape as in the USD or glb.
Please try to change this~~

~~I also want you to do a few adaptations on the UI
There should also be a way to set a fully custom gradient and also edit the preset ones
So change the colour positions, flip the direction or choose different colours
Also there should be an option to apply a method to the visualization values (as log, or choose well-fitting ones) to make smaller or larger differences more clear
Also good standard gradients for the different view results~~

~~Also I want to be able to set the sun path custom around one or several selected objects~~

~~I also want to have a small change on the view results: I want to be able to have a result with all virtual ground and obstruction joined
Please plan this accordingly~~
*implemented*

## Prompt 4

___
2026|11|22 - 14:50 pm

~~There is a problem with the materials:
The 3D view shows materials correctly, however if the simulation is run, all materials are gone afterwards - even though only the receivers should be coloured differently after
Also I would like to be able to have different display options (as the USD viewer has - so wireframe and so on)
Except the result meshes should not be influenced by that, but always shown as just pure coloured meshes~~

~~Also on "All around" ground always returns 0 - why is that? Please investigate and try to fix that
Another thing I want you to add is that the settings (in both daylight and views) can also be set back to their default settings~~
*implemented*

## Prompt 5

___
2026|11|22 - 18:09 pm

~~I also want an option that the user can save different analysis sets
So the user can set different sets of receiver/obstruction and so on for different analytics (as for example some meshes may need facade analytics, some all around or daylight, some may need illuminance for interiors or radiation for calculation for solar panels)
So I want to be able to save sets of mesh settings, with simulation settings and selected results~~

~~Also concerning the UI, it can happen that large numbers are not shown correctly in the UI - can you make sure that too large numbers get scientific notation to prevent this~~

~~Please plan this accordingly~~
*implemented*

## Prompt 6

___
2026|11|22 - 18:09 pm

~~Then please double check that the CLIs have all functionality and that the bindings for the core for all examples are well documented, with examples well explained and with lots of explanatory comments
Please add MCP functionality for the view analysis and update the colour setting, so the AI can choose colours also fitting to the targets defined by the user~~
*implemented*

## Prompt 7

___
2026|11|22 - 15:15 pm

~~Please add for each setting on the analysis a small diagram of the current setting, that shows diagrammatically what the current setting is
So for views only under "field of view" and for "daylight" under "time"
Please for views also (similar to the sun path) add a visualization on the mesh directly which would preview the view fields according to the settings - make sure that it only shows it kind of like a camera and make sure it will not compromise the performance of the viewer with many analytics parts
Also make sure it can, same as the sun path, be turned on and off, and also edits can be made, such as scaling it and so on, but it should show the user the raycast field taken into account
Also please do a small change on the analytics meshes - I want to be able to also show the wireframe on those, so if a view with wireframe is toggled, the analysis mesh should also show wires, but just in addition to the still coloured result mesh~~
*implemented*

## Prompt 8

___
2026|11|22 - 14:55 pm

~~Please make sure that there is an additional tab which can show accumulated views on meshes
That tab should always be on the right, no matter how many tabs like currently "daylight" or "view analysis" will be added
In this one I want to be able to create custom views, which either just take specific meshes from the analytics, but if meshes have several analyses, they can also be combined (with a weighting and also functions that can be applied on the values and visualizations)
So I could for example try to apply several results on a facade surface, to evaluate a cumulative result on the "performance" of it and visualize that accordingly
Also in this view, but also in the other result views, it should be possible to sample values on the 3D mesh - so show values directly in the 3D view over the gradient (only if not covered by other meshes, and it should also make sure that there are not too dense/too many value previews on each vertex if zoomed out, it should not compromise the performance of the viewer and should be toggleable - by default off)
Please make sure that this visualization tab and the corresponding visualization also have full MCP access~~
*implemented*

## Prompt 9

___
2026|11|22 - 10:24 am

~~Make sure it is running with the latest USD_WebViewer main branch~~
*implemented*
